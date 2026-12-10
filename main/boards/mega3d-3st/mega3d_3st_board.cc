// DB MEGA3D 3ST: ESP32-S3 N16R8, JD9853 240x296 LCD (landscape), CST816D touch,
// ES8311 + ES7210 audio, ADC battery sense. See config.h for pin provenance.

#include "wifi_board.h"
#include "codecs/box_audio_codec.h"
#include "display/lcd_display.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "mcp_server.h"
#include "adc_battery_monitor.h"
#include "assets/lang_config.h"
#include "idle_manager.h"
#include "kid/schedule.h"
#include "kid/ui.h"
#include "kid_display.h"
#include "kid_platform.h"

#include <esp_log.h>
#include <esp_system.h>
#include <driver/i2c_master.h>
#include <driver/spi_master.h>
#include <driver/gpio.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_nv3023.h>
#include <esp_lcd_touch_cst816s.h>
#include <esp_lvgl_port.h>
#include <lvgl.h>
#include <ssid_manager.h>
#include <wifi_manager.h>
#include <cstdlib>
#include <ctime>
#include <driver/rtc_io.h>
#include <driver/usb_serial_jtag.h>
#include <esp_sleep.h>

#define TAG "Mega3d3st"

namespace {

// Caps every volume change (buttons, settings, the chatbot's MCP tool) at a
// child-safe level.
class KidAudioCodec : public BoxAudioCodec {
public:
    using BoxAudioCodec::BoxAudioCodec;
    void SetOutputVolume(int volume) override {
        BoxAudioCodec::SetOutputVolume(volume > KID_MAX_VOLUME ? KID_MAX_VOLUME : volume);
    }
};

// Vendor init sequence for the JD9853 panel, copied from the stock firmware.
// The NV3023 driver only sends these commands; MADCTL (0x36) and display-on
// are issued afterwards through esp_lcd_panel_* calls.
const nv3023_lcd_init_cmd_t kLcdInitCmds[] = {
    {0xDF, (uint8_t[]){0x98, 0x53}, 2, 0},
    {0xDE, (uint8_t[]){0x00}, 1, 0},
    {0xB2, (uint8_t[]){0x25}, 1, 0},
    {0xB7, (uint8_t[]){0x00, 0x29, 0x00, 0x51}, 4, 0},
    {0xBB, (uint8_t[]){0x4F, 0x1A, 0x55, 0x73, 0x63, 0xF0}, 6, 0},
    {0xC0, (uint8_t[]){0x44, 0xA4}, 2, 0},
    {0xC1, (uint8_t[]){0x12}, 1, 0},
    {0xC3, (uint8_t[]){0x7D, 0x07, 0x14, 0x06, 0xC8, 0x71, 0x6C, 0x77}, 8, 0},
    {0xC4, (uint8_t[]){0x00, 0x00, 0x94, 0x79, 0x25, 0x0A, 0x16, 0x79, 0x25, 0x0A, 0x16, 0x82}, 12, 0},
    {0xC8, (uint8_t[]){0x3F, 0x34, 0x2D, 0x26, 0x2B, 0x2B, 0x25, 0x24, 0x23, 0x22, 0x20, 0x17, 0x14, 0x0E, 0x06, 0x00,
                       0x3F, 0x34, 0x2D, 0x26, 0x2B, 0x2B, 0x25, 0x24, 0x23, 0x22, 0x20, 0x17, 0x14, 0x0E, 0x06, 0x00}, 32, 0},
    {0xD0, (uint8_t[]){0x04, 0x06, 0x6B, 0x0F, 0x00}, 5, 0},
    {0xD7, (uint8_t[]){0x00, 0x30}, 2, 0},
    {0xE6, (uint8_t[]){0x10}, 1, 0},
    {0xDE, (uint8_t[]){0x01}, 1, 0},
    {0xB7, (uint8_t[]){0x03, 0x13, 0xEF, 0x35, 0x35}, 5, 0},
    {0xC1, (uint8_t[]){0x14, 0x15, 0xC0}, 3, 0},
    {0xC2, (uint8_t[]){0x06, 0x3A}, 2, 0},
    {0xC4, (uint8_t[]){0x72, 0x12}, 2, 0},
    {0xBE, (uint8_t[]){0x00}, 1, 0},
    {0xDE, (uint8_t[]){0x00}, 1, 0},
    {0x35, (uint8_t[]){0x00}, 1, 0},
    {0x3A, (uint8_t[]){0x05}, 1, 0},
    {0x2A, (uint8_t[]){0x00, 0x00, 0x00, 0xEF}, 4, 0},
    {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0x27}, 4, 0},
    {0x11, (uint8_t[]){0x00}, 0, 120},
};

}  // namespace

class Mega3d3stBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_ = nullptr;
    Button main_button_;
    Button volume_up_button_;
    Button volume_down_button_;
    KidDisplay* display_ = nullptr;
    KidPlatform kid_platform_;
    // Only open the Wi-Fi setup hotspot when someone asked for it (settings
    // menu); otherwise the device stays offline on the launcher.
    bool wifi_setup_requested_ = false;
    AdcBatteryMonitor* battery_monitor_ = nullptr;
    IdleManager idle_;

    static bool IsCharging() {
        return gpio_get_level(BATTERY_CHARGING_PIN) == 0;
    }

    void InitializeBattery() {
        gpio_config_t cfg = {};
        cfg.pin_bit_mask = 1ULL << BATTERY_CHARGING_PIN;
        cfg.mode = GPIO_MODE_INPUT;
        cfg.pull_up_en = GPIO_PULLUP_ENABLE;
        ESP_ERROR_CHECK(gpio_config(&cfg));
        // Divider ratio assumed 1:1; compare the reported level with the stock
        // firmware before relying on it.
        battery_monitor_ = new AdcBatteryMonitor(BATTERY_ADC_UNIT, BATTERY_ADC_CHANNEL, 100000, 100000, GPIO_NUM_NC);
    }

    // Undo what EnterDeepSleep() set up, after waking from deep sleep.
    static void ReleaseSleepHolds() {
        gpio_deep_sleep_hold_dis();
        gpio_hold_dis(AUDIO_CODEC_PA_PIN);
        gpio_hold_dis(DISPLAY_BACKLIGHT_PIN);
        rtc_gpio_deinit(MAIN_BUTTON_GPIO);  // back to a digital input for Button
        rtc_gpio_deinit(TOUCH_INT_GPIO);
        // Logged now and again a few seconds later (the USB log is often not
        // connected yet this early after a wake-up).
        LogWakeCause();
        static esp_timer_handle_t again = nullptr;
        esp_timer_create_args_t args = {};
        args.callback = [](void*) { LogWakeCause(); };
        args.name = "wake_log";
        if (esp_timer_create(&args, &again) == ESP_OK) esp_timer_start_once(again, 8 * 1000 * 1000);
    }

    static void LogWakeCause() {
        const uint32_t causes = esp_sleep_get_wakeup_causes();
        if (causes & BIT(ESP_SLEEP_WAKEUP_TIMER)) ESP_LOGI(TAG, "Woke up by timer (alarm coming)");
        if (causes & BIT(ESP_SLEEP_WAKEUP_EXT1)) ESP_LOGI(TAG, "Woke up by the power button");
        if (causes & BIT(ESP_SLEEP_WAKEUP_EXT0)) ESP_LOGI(TAG, "Woke up by a touch");
    }

    // Something is going on that must keep the screen on: a conversation, a
    // notification, a firmware upgrade, Wi-Fi setup. Starting, idle and
    // activating do not count: activation retries for hours (and then stays
    // "activating") when the server cannot be reached, which used to keep the
    // screen on forever.
    static bool ChatBusyState() {
        switch (Application::GetInstance().GetDeviceState()) {
            case kDeviceStateWifiConfiguring:
            case kDeviceStateConnecting:
            case kDeviceStateListening:
            case kDeviceStateSpeaking:
            case kDeviceStateNotifying:
            case kDeviceStateUpgrading:
            case kDeviceStateAudioTesting: return true;
            default: return false;
        }
    }

    // What keeps the device awake, or nullptr.
    const char* BusyReason() {
        if (ChatBusyState()) return "chat";
        if (kid::ui::AlarmBusy()) return "alarm";
        if (kid::ui::KeepScreenOn()) return "flashlight";
        if (kid_platform_.ParentModeActive()) return "parent mode";
        if (IsInWifiConfigMode()) return "wifi setup";
        if (kid_platform_.MediaPlaying()) return "media";
        if (kid_platform_.RobotActive()) return "robot";
        return nullptr;
    }

    bool Busy() { return BusyReason() != nullptr; }

    bool MayDeepSleep() {
#ifndef KID_SLEEP_TEST
        if (IsCharging()) return false;
        if (usb_serial_jtag_is_connected()) return false;  // plugged into a computer
#endif
        if (Busy()) return false;
        if (!kid_platform_.ClockValid()) return true;  // no alarms can ring anyway
        lvgl_port_lock(0);
        const int64_t next = kid::ui::NextAlarmLocal();
        lvgl_port_unlock();
        return next == kid::kNever || next - kid_platform_.NowLocal() > 3 * 60;
    }

    void EnterDeepSleep() {
        lvgl_port_lock(0);
        kid::ui::PrepareForSleep();
        const int64_t next = kid::ui::NextAlarmLocal();
        lvgl_port_unlock();

        // Quiet and dark while asleep: speaker amplifier and backlight held low.
        GetBacklight()->SetBrightness(0);
        if (display_) display_->SetScreenOff(true);
        gpio_set_level(AUDIO_CODEC_PA_PIN, 0);
        gpio_hold_en(AUDIO_CODEC_PA_PIN);
        gpio_reset_pin(DISPLAY_BACKLIGHT_PIN);
        gpio_set_direction(DISPLAY_BACKLIGHT_PIN, GPIO_MODE_OUTPUT);
        gpio_set_level(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT ? 1 : 0);
        gpio_hold_en(DISPLAY_BACKLIGHT_PIN);
        gpio_deep_sleep_hold_en();

        // Wake up shortly before the next alarm/reminder (boot takes a few s).
        if (next != kid::kNever && kid_platform_.ClockValid()) {
            const int64_t wake_in = next - kid_platform_.NowLocal() - 45;
            esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(wake_in > 1 ? wake_in : 1) * 1000000ULL);
            ESP_LOGI(TAG, "Deep sleep; timer wake in %lld s", static_cast<long long>(wake_in));
        } else {
            ESP_LOGI(TAG, "Deep sleep; no alarm set");
        }
        // The power button (active high) wakes the device, and so does a touch:
        // the touch controller pulses its INT line low (EXT0 keeps the RTC
        // pads powered, so the pulls below stay on).
        rtc_gpio_pullup_dis(MAIN_BUTTON_GPIO);
        rtc_gpio_pulldown_dis(MAIN_BUTTON_GPIO);  // pulled down on the board
        esp_sleep_enable_ext1_wakeup_io(1ULL << MAIN_BUTTON_GPIO, ESP_EXT1_WAKEUP_ANY_HIGH);
        rtc_gpio_init(TOUCH_INT_GPIO);
        rtc_gpio_set_direction(TOUCH_INT_GPIO, RTC_GPIO_MODE_INPUT_ONLY);
        rtc_gpio_pulldown_dis(TOUCH_INT_GPIO);
        rtc_gpio_pullup_en(TOUCH_INT_GPIO);
        esp_sleep_enable_ext0_wakeup(TOUCH_INT_GPIO, 0);
        vTaskDelay(pdMS_TO_TICKS(100));  // let the log out
        esp_deep_sleep_start();
    }

    void InitializeIdle() {
        IdleManager::Hooks hooks;
        hooks.set_brightness = [this](int level) { GetBacklight()->SetBrightness(static_cast<uint8_t>(level)); };
        hooks.restore_brightness = [this]() { GetBacklight()->RestoreBrightness(); };
        hooks.screen_off_changed = [this](bool off) {
            if (display_) display_->SetScreenOff(off);
        };
        hooks.busy = [this]() {
            // Called once a second; say every 2 min what keeps the screen on.
            static int busy_s = 0;
            const char* why = BusyReason();
            busy_s = why ? busy_s + 1 : 0;
            if (why && busy_s % 120 == 0) ESP_LOGI(TAG, "Screen kept on: %s", why);
            return why != nullptr;
        };
        hooks.must_wake = []() { return kid::ui::AlarmBusy() || ChatBusyState(); };
        hooks.may_deep_sleep = [this]() { return MayDeepSleep(); };
        hooks.enter_deep_sleep = [this]() { EnterDeepSleep(); };
        idle_.Start(std::move(hooks));
    }

    void InitializeI2c() {
        i2c_master_bus_config_t cfg = {};
        cfg.i2c_port = I2C_NUM_0;
        cfg.sda_io_num = AUDIO_CODEC_I2C_SDA_PIN;
        cfg.scl_io_num = AUDIO_CODEC_I2C_SCL_PIN;
        cfg.clk_source = I2C_CLK_SRC_DEFAULT;
        cfg.glitch_ignore_cnt = 7;
        cfg.flags.enable_internal_pullup = 1;
        ESP_ERROR_CHECK(i2c_new_master_bus(&cfg, &i2c_bus_));
    }

    void InitializeSpi() {
        spi_bus_config_t cfg = {};
        cfg.mosi_io_num = DISPLAY_SPI_MOSI_PIN;
        cfg.miso_io_num = GPIO_NUM_NC;
        cfg.sclk_io_num = DISPLAY_SPI_SCLK_PIN;
        cfg.quadwp_io_num = GPIO_NUM_NC;
        cfg.quadhd_io_num = GPIO_NUM_NC;
        cfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(DISPLAY_SPI_HOST, &cfg, SPI_DMA_CH_AUTO));
    }

    void InitializeDisplay() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_SPI_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = 0;
        io_config.pclk_hz = DISPLAY_SPI_PCLK_HZ;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(DISPLAY_SPI_HOST, &io_config, &panel_io));

        nv3023_vendor_config_t vendor_config = {};
        vendor_config.init_cmds = kLcdInitCmds;
        vendor_config.init_cmds_size = sizeof(kLcdInitCmds) / sizeof(kLcdInitCmds[0]);

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RST_PIN;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        panel_config.vendor_config = &vendor_config;
        ESP_ERROR_CHECK(esp_lcd_new_panel_nv3023(panel_io, &panel_config, &panel));

        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
        vTaskDelay(pdMS_TO_TICKS(15));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
        ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY));
        ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y));
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel, DISPLAY_INVERT_COLOR));

        display_ = new KidDisplay(panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y,
                                  DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY, &kid_platform_);
        kid_platform_.on_open_wifi_setup = [this]() { OpenWifiSetup(); };
        // Touching the screen counts as activity, like pressing a button.
        display_->on_touch = [this]() { idle_.Activity(); };
    }

    void InitializeTouch() {
        esp_lcd_panel_io_handle_t tp_io = nullptr;
        esp_lcd_panel_io_i2c_config_t tp_io_config = {};
        tp_io_config.dev_addr = TOUCH_I2C_ADDR;
        tp_io_config.scl_speed_hz = 400 * 1000;
        tp_io_config.control_phase_bytes = 1;
        tp_io_config.dc_bit_offset = 0;
        tp_io_config.lcd_cmd_bits = 8;
        tp_io_config.lcd_param_bits = 0;
        tp_io_config.flags.disable_control_phase = 1;
        if (esp_lcd_new_panel_io_i2c(i2c_bus_, &tp_io_config, &tp_io) != ESP_OK) {
            ESP_LOGE(TAG, "Touch I2C IO init failed");
            return;
        }

        esp_lcd_touch_config_t tp_cfg = {};
        tp_cfg.x_max = TOUCH_SWAP_XY ? DISPLAY_HEIGHT : DISPLAY_WIDTH;
        tp_cfg.y_max = TOUCH_SWAP_XY ? DISPLAY_WIDTH : DISPLAY_HEIGHT;
        tp_cfg.rst_gpio_num = GPIO_NUM_NC;
        tp_cfg.int_gpio_num = GPIO_NUM_NC;
        tp_cfg.flags.swap_xy = TOUCH_SWAP_XY;
        tp_cfg.flags.mirror_x = TOUCH_MIRROR_X;
        tp_cfg.flags.mirror_y = TOUCH_MIRROR_Y;

        esp_lcd_touch_handle_t tp = nullptr;
        if (esp_lcd_touch_new_i2c_cst816s(tp_io, &tp_cfg, &tp) != ESP_OK) {
            ESP_LOGE(TAG, "CST816D touch init failed");
            return;
        }
        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = lv_display_get_default(),
            .handle = tp,
        };
        lvgl_port_add_touch(&touch_cfg);
        ESP_LOGI(TAG, "Touch initialized");
    }

    void ChangeVolume(int delta) {
        if (idle_.Activity()) return;  // the first press only wakes the screen
        auto codec = GetAudioCodec();
        int volume = codec->output_volume() + delta;
        if (volume < 0) volume = 0;
        if (volume > KID_MAX_VOLUME) volume = KID_MAX_VOLUME;
        codec->SetOutputVolume(volume);
        // The stock notification is drawn on the chat screen, hidden behind
        // the kid UI: show the level there instead.
        lvgl_port_lock(0);
        kid::ui::ShowVolume(volume, KID_MAX_VOLUME);
        lvgl_port_unlock();
    }

    void InitializeButtons() {
        // Main (power) button, one press: the screen off, or on again. While
        // the chatbot is listening or speaking, a press ends the chat instead.
        // The power circuit pulses GPIO1 about every 0.2 s while the button is
        // held (holding it a few seconds switches the device off in hardware),
        // so iot_button's click counting is useless here: pulses closer than
        // 0.4 s are one press, acted on at its first pulse.
        main_button_.OnPressDown([this]() {
            static int64_t last_us = -1000000;
            const int64_t now = esp_timer_get_time();
            const bool new_press = now - last_us > 400 * 1000;
            last_us = now;
            if (!new_press) return;
            ESP_LOGI(TAG, "Power button");
            if (idle_.Activity()) return;  // the screen was off: just wake it
            const auto state = Application::GetInstance().GetDeviceState();
            if (state == kDeviceStateListening || state == kDeviceStateSpeaking) {
                Application::GetInstance().ToggleChatState();
                return;
            }
            idle_.ScreenOffNow();
        });

        // Holding a volume button behaves like a click: no jump to 100% or mute
        // on a child's device.
        volume_up_button_.OnClick([this]() { ChangeVolume(10); });
        volume_up_button_.OnLongPress([this]() { ChangeVolume(10); });
        volume_down_button_.OnClick([this]() { ChangeVolume(-10); });
        volume_down_button_.OnLongPress([this]() { ChangeVolume(-10); });
    }

protected:
    // Called by WifiBoard when there is no saved network or the connection
    // timed out. Stay on the launcher and keep trying in the background
    // instead of blocking the device on the setup hotspot.
    void StartWifiConfigMode() override {
        if (kid_platform_.ParentModeActive()) return;  // our hotspot owns Wi-Fi
        if (wifi_setup_requested_) {
            WifiBoard::StartWifiConfigMode();
            return;
        }
        in_config_mode_ = false;
        if (!SsidManager::GetInstance().GetSsidList().empty()) {
            ESP_LOGW(TAG, "Wi-Fi not reachable, staying offline and retrying");
            WifiManager::GetInstance().StartStation();
        } else {
            ESP_LOGW(TAG, "No saved Wi-Fi, staying offline");
        }
    }

public:
    // Opens the stock Wi-Fi setup hotspot (from the kid settings screen).
    void OpenWifiSetup() {
        wifi_setup_requested_ = true;
        EnterWifiConfigMode();
    }

    Mega3d3stBoard()
        : main_button_(MAIN_BUTTON_GPIO, true),
          volume_up_button_(VOLUME_UP_BUTTON_GPIO),
          volume_down_button_(VOLUME_DOWN_BUTTON_GPIO) {
        // time() is kept in UTC (CONFIG_SYSTEM_TIME_IS_UTC); local time is ICT.
        setenv("TZ", "ICT-7", 1);
        tzset();
        ReleaseSleepHolds();
        // GPIO1 has a pull-down on the board, and the button's signal is too
        // weak against the chip's own pull-down as well (no press was ever
        // seen with it on): no internal pulls. Button (a member, built before
        // this) turned the pull-down on.
        gpio_pullup_dis(MAIN_BUTTON_GPIO);
        gpio_pulldown_dis(MAIN_BUTTON_GPIO);
        ESP_LOGI(TAG, "Reset reason %d", static_cast<int>(esp_reset_reason()));
        kid_platform_.Initialize();
        InitializeBattery();
        InitializeI2c();
        InitializeSpi();
        InitializeDisplay();
        InitializeTouch();
        InitializeButtons();
        GetBacklight()->RestoreBrightness();
        InitializeIdle();
    }

    AudioCodec* GetAudioCodec() override {
        static KidAudioCodec audio_codec(i2c_bus_, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
                                         AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS,
                                         AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN, AUDIO_CODEC_PA_PIN,
                                         AUDIO_CODEC_ES8311_ADDR, AUDIO_CODEC_ES7210_ADDR, AUDIO_INPUT_REFERENCE);
        // A volume saved earlier (stock firmware, old builds) may exceed the limit.
        static bool volume_checked = false;
        if (!volume_checked) {
            volume_checked = true;
            if (audio_codec.output_volume() > KID_MAX_VOLUME) audio_codec.SetOutputVolume(KID_MAX_VOLUME);
        }
        return &audio_codec;
    }

    Display* GetDisplay() override { return display_; }

    Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }

    bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        charging = IsCharging();
        discharging = !charging;
        level = battery_monitor_->GetBatteryLevel();
        return true;
    }

    void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) idle_.Activity();  // chat is active
        WifiBoard::SetPowerSaveLevel(level);
    }
};

DECLARE_BOARD(Mega3d3stBoard);
