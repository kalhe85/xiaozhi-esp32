// Bluetooth link to an OhStem Rio robot (Nordic UART Service), for
// kid::Platform's Robot* calls. Bluetooth is only switched on while the link
// is wanted (Start .. Stop) so the controller's memory is free otherwise.
// The robot runs a small bridge script (tools/rio/main.py in the kid apps
// repo): a write "\x16<command>" runs one command, and it notifies
// "\x15\x16<reply>" when the command is done.
#pragma once

#include <deque>
#include <mutex>
#include <string>

#include "kid/platform.h"

struct ble_gap_event;
struct ble_gatt_error;
struct ble_gatt_svc;
struct ble_gatt_chr;
struct ble_gatt_dsc;
struct ble_gatt_attr;

class RobotLink {
public:
    // Switches Bluetooth on and looks for a robot ("ohstem-..."), then
    // connects. Calling it again while searching/connected does nothing;
    // after kNotFound it searches again.
    void Start();
    // Disconnects and switches Bluetooth off.
    void Stop();
    kid::Platform::RobotState GetState();
    bool Send(const std::string& command);
    bool Receive(std::string& reply);

private:
    std::mutex mutex_;
    kid::Platform::RobotState state_ = kid::Platform::RobotState::kOff;
    bool running_ = false;  // NimBLE initialised
    std::deque<std::string> replies_;
    uint8_t own_addr_type_ = 0;
    uint16_t conn_ = 0xffff;
    uint16_t svc_end_ = 0;
    uint16_t rx_handle_ = 0;  // we write commands here
    uint16_t tx_handle_ = 0;  // the robot notifies here
    uint16_t cccd_handle_ = 0;

    void Scan();
    void Fail();
    static void HostTask(void* arg);
    static void OnSync();
    static void OnReset(int reason);
    static int OnGapEvent(ble_gap_event* event, void* arg);
    static int OnService(uint16_t conn, const ble_gatt_error* error, const ble_gatt_svc* svc, void* arg);
    static int OnCharacteristic(uint16_t conn, const ble_gatt_error* error, const ble_gatt_chr* chr,
                                void* arg);
    static int OnDescriptor(uint16_t conn, const ble_gatt_error* error, uint16_t chr_val_handle,
                            const ble_gatt_dsc* dsc, void* arg);
    static int OnSubscribed(uint16_t conn, const ble_gatt_error* error, ble_gatt_attr* attr, void* arg);
};
