#include "robot_link.h"

#include <cstring>

#include <esp_log.h>
#include <host/ble_hs.h>
#include <host/util/util.h>
#include <nimble/nimble_port.h>
#include <nimble/nimble_port_freertos.h>

#define TAG "RobotLink"

namespace {

using State = kid::Platform::RobotState;

RobotLink* g_link = nullptr;  // NimBLE callbacks have no object

constexpr const char* kNamePrefix = "ohstem-";
constexpr int32_t kScanMs = 10000;
constexpr int32_t kConnectMs = 8000;
constexpr uint8_t kCommandPrefix = 0x16;
constexpr uint8_t kReplyPrefix = 0x15;  // added by the robot's ble.send()
constexpr size_t kMaxReplies = 16;

// Nordic UART Service, little-endian for NimBLE.
const ble_uuid128_t kNusService = BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3,
                                                   0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e);
const ble_uuid128_t kNusRx = BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3,
                                              0xb5, 0x02, 0x00, 0x40, 0x6e);
const ble_uuid128_t kNusTx = BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3,
                                              0xb5, 0x03, 0x00, 0x40, 0x6e);

const ble_uuid16_t kCccd = BLE_UUID16_INIT(BLE_GATT_DSC_CLT_CFG_UUID16);

bool IsRobotName(const uint8_t* name, uint8_t len) {
    const size_t n = strlen(kNamePrefix);
    return name && len >= n && memcmp(name, kNamePrefix, n) == 0;
}

}  // namespace

void RobotLink::Start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) {
        if (state_ == State::kNotFound) {
            state_ = State::kSearching;
            Scan();
        }
        return;
    }
    g_link = this;
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init: %s", esp_err_to_name(err));
        state_ = State::kNotFound;
        return;
    }
    ble_hs_cfg.sync_cb = OnSync;
    ble_hs_cfg.reset_cb = OnReset;
    running_ = true;
    state_ = State::kSearching;
    replies_.clear();
    conn_ = BLE_HS_CONN_HANDLE_NONE;
    nimble_port_freertos_init(HostTask);
    ESP_LOGI(TAG, "Bluetooth on");
}

void RobotLink::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) return;
        if (conn_ != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(conn_, BLE_ERR_REM_USER_CONN_TERM);
        ble_gap_disc_cancel();
        running_ = false;
        state_ = State::kOff;
        conn_ = BLE_HS_CONN_HANDLE_NONE;
        replies_.clear();
    }
    // Not under the lock: stopping waits for the host task, whose callbacks
    // take the lock.
    if (nimble_port_stop() == 0) nimble_port_deinit();
    ESP_LOGI(TAG, "Bluetooth off");
}

kid::Platform::RobotState RobotLink::GetState() {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

bool RobotLink::Send(const std::string& command) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != State::kConnected || command.empty() || command.size() > 19) return false;
    uint8_t buf[20];
    buf[0] = kCommandPrefix;
    memcpy(buf + 1, command.data(), command.size());
    int rc = ble_gattc_write_flat(conn_, rx_handle_, buf, command.size() + 1, nullptr, nullptr);
    if (rc != 0) ESP_LOGW(TAG, "write %s: %d", command.c_str(), rc);
    return rc == 0;
}

bool RobotLink::Receive(std::string& reply) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (replies_.empty()) return false;
    reply = std::move(replies_.front());
    replies_.pop_front();
    return true;
}

// ---- Under mutex_ or in the host task ---------------------------------------

void RobotLink::Scan() {
    ble_gap_disc_params params = {};
    params.filter_duplicates = 1;
    params.passive = 0;  // the name may only be in the scan response
    int rc = ble_gap_disc(own_addr_type_, kScanMs, &params, OnGapEvent, nullptr);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "scan: %d", rc);
        state_ = State::kNotFound;
    }
}

void RobotLink::Fail() {
    if (conn_ != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(conn_, BLE_ERR_REM_USER_CONN_TERM);
    state_ = State::kNotFound;
}

void RobotLink::HostTask(void*) {
    nimble_port_run();  // returns after nimble_port_stop()
    nimble_port_freertos_deinit();
}

void RobotLink::OnReset(int reason) { ESP_LOGW(TAG, "host reset: %d", reason); }

void RobotLink::OnSync() {
    RobotLink* self = g_link;
    std::lock_guard<std::mutex> lock(self->mutex_);
    if (!self->running_) return;
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &self->own_addr_type_);
    self->Scan();
}

int RobotLink::OnGapEvent(ble_gap_event* event, void*) {
    RobotLink* self = g_link;
    std::lock_guard<std::mutex> lock(self->mutex_);
    if (!self->running_) return 0;
    switch (event->type) {
        case BLE_GAP_EVENT_DISC: {
            ble_hs_adv_fields fields;
            if (ble_hs_adv_parse_fields(&fields, event->disc.data, event->disc.length_data) != 0) return 0;
            if (!IsRobotName(fields.name, fields.name_len)) return 0;
            ESP_LOGI(TAG, "found %.*s", fields.name_len, reinterpret_cast<const char*>(fields.name));
            ble_gap_disc_cancel();
            int rc = ble_gap_connect(self->own_addr_type_, &event->disc.addr, kConnectMs, nullptr, OnGapEvent,
                                     nullptr);
            if (rc != 0) {
                ESP_LOGW(TAG, "connect: %d", rc);
                self->state_ = State::kNotFound;
            }
            return 0;
        }
        case BLE_GAP_EVENT_DISC_COMPLETE:
            if (self->state_ == State::kSearching && self->conn_ == BLE_HS_CONN_HANDLE_NONE &&
                !ble_gap_conn_active()) {
                self->state_ = State::kNotFound;
            }
            return 0;
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status != 0) {
                ESP_LOGW(TAG, "connect failed: %d", event->connect.status);
                self->state_ = State::kNotFound;
                return 0;
            }
            self->conn_ = event->connect.conn_handle;
            self->rx_handle_ = self->tx_handle_ = self->cccd_handle_ = self->svc_end_ = 0;
            ble_gattc_exchange_mtu(self->conn_, nullptr, nullptr);
            if (ble_gattc_disc_svc_by_uuid(self->conn_, &kNusService.u, OnService, nullptr) != 0) self->Fail();
            return 0;
        case BLE_GAP_EVENT_DISCONNECT:
            ESP_LOGI(TAG, "disconnected: %d", event->disconnect.reason);
            self->conn_ = BLE_HS_CONN_HANDLE_NONE;
            self->state_ = State::kNotFound;
            return 0;
        case BLE_GAP_EVENT_NOTIFY_RX: {
            if (event->notify_rx.attr_handle != self->tx_handle_) return 0;
            uint8_t buf[64];
            uint16_t len = OS_MBUF_PKTLEN(event->notify_rx.om);
            if (len > sizeof(buf)) len = sizeof(buf);
            if (os_mbuf_copydata(event->notify_rx.om, 0, len, buf) != 0) return 0;
            // Our replies only ("\x15\x16..."); REPL text and other messages are ignored.
            if (len < 3 || buf[0] != kReplyPrefix || buf[1] != kCommandPrefix) return 0;
            std::string reply(reinterpret_cast<const char*>(buf + 2), len - 2);
            while (!reply.empty() && (reply.back() == '\n' || reply.back() == '\r')) reply.pop_back();
            if (self->replies_.size() >= kMaxReplies) self->replies_.pop_front();
            self->replies_.push_back(std::move(reply));
            return 0;
        }
        default:
            return 0;
    }
}

int RobotLink::OnService(uint16_t conn, const ble_gatt_error* error, const ble_gatt_svc* svc, void*) {
    RobotLink* self = g_link;
    std::lock_guard<std::mutex> lock(self->mutex_);
    if (!self->running_ || conn != self->conn_) return 0;
    if (error->status == 0) {
        self->svc_end_ = svc->end_handle;
        return ble_gattc_disc_all_chrs(conn, svc->start_handle, svc->end_handle, OnCharacteristic, nullptr);
    }
    if (error->status != BLE_HS_EDONE || self->svc_end_ == 0) {
        ESP_LOGW(TAG, "no UART service: %d", error->status);
        self->Fail();
    }
    return 0;
}

int RobotLink::OnCharacteristic(uint16_t conn, const ble_gatt_error* error, const ble_gatt_chr* chr, void*) {
    RobotLink* self = g_link;
    std::lock_guard<std::mutex> lock(self->mutex_);
    if (!self->running_ || conn != self->conn_) return 0;
    if (error->status == 0) {
        if (ble_uuid_cmp(&chr->uuid.u, &kNusRx.u) == 0) self->rx_handle_ = chr->val_handle;
        if (ble_uuid_cmp(&chr->uuid.u, &kNusTx.u) == 0) self->tx_handle_ = chr->val_handle;
        return 0;
    }
    if (error->status != BLE_HS_EDONE || !self->rx_handle_ || !self->tx_handle_) {
        ESP_LOGW(TAG, "UART characteristics missing: %d", error->status);
        self->Fail();
        return 0;
    }
    if (ble_gattc_disc_all_dscs(conn, self->tx_handle_, self->svc_end_, OnDescriptor, nullptr) != 0) self->Fail();
    return 0;
}

int RobotLink::OnDescriptor(uint16_t conn, const ble_gatt_error* error, uint16_t, const ble_gatt_dsc* dsc,
                            void*) {
    RobotLink* self = g_link;
    std::lock_guard<std::mutex> lock(self->mutex_);
    if (!self->running_ || conn != self->conn_) return 0;
    if (error->status == 0) {
        if (!self->cccd_handle_ && ble_uuid_cmp(&dsc->uuid.u, &kCccd.u) == 0) {
            self->cccd_handle_ = dsc->handle;
        }
        return 0;
    }
    if (!self->cccd_handle_) self->cccd_handle_ = self->tx_handle_ + 1;  // the usual place
    static const uint8_t kNotify[2] = {1, 0};
    if (ble_gattc_write_flat(conn, self->cccd_handle_, kNotify, sizeof(kNotify), OnSubscribed, nullptr) != 0) {
        self->Fail();
    }
    return 0;
}

int RobotLink::OnSubscribed(uint16_t conn, const ble_gatt_error* error, ble_gatt_attr*, void*) {
    RobotLink* self = g_link;
    std::lock_guard<std::mutex> lock(self->mutex_);
    if (!self->running_ || conn != self->conn_) return 0;
    if (error->status != 0) {
        ESP_LOGW(TAG, "subscribe: %d", error->status);
        self->Fail();
        return 0;
    }
    ESP_LOGI(TAG, "robot ready");
    self->state_ = State::kConnected;
    return 0;
}
