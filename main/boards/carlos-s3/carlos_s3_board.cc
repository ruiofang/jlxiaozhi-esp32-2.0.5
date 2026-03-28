#include "wifi_board.h"
#include "codecs/box_audio_codec.h"
#include "display/lcd_display.h"
#include "esp_lcd_ili9341.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "i2c_device.h"

#include <esp_log.h>
#include <esp_lcd_panel_vendor.h>
#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <wifi_station.h>
#include <esp_lvgl_port.h>
#include <lvgl.h>

#include "axp173.h"
#include "power_save_timer.h"
#include "settings.h"
#include "assets/lang_config.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "mcp_tools.h"
#include "led/led.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <atomic>

// 全局pmic指针定义，供功放/电源等全局控制使用
Axp173* g_pmic_ptr = nullptr;

// 前向声明
class CarlosS3Board;

#define TAG "CarlosS3Board"

LV_FONT_DECLARE(font_puhui_basic_20_4);
LV_FONT_DECLARE(font_awesome_20_4);

// Init ili9341 by custom cmd (converted from vendor's WriteCom/WriteData sequence)
static const ili9341_lcd_init_cmd_t vendor_specific_init[] = {
    {0xB4, (uint8_t []){0x80}, 1, 0},
    {0xB7, (uint8_t []){0xFF, 0x44, 0x04, 0x44, 0x04, 0x02, 0x04}, 7, 0},
    {0xBA, (uint8_t []){0x1F, 0x11, 0x20}, 3, 0},
    {0xBB, (uint8_t []){0x74, 0x77, 0x33}, 3, 0},
    {0xCD, (uint8_t []){0x26, 0x26, 0x00}, 3, 0},
    {0xE8, (uint8_t []){0x11, 0x11, 0x33, 0x11, 0x55}, 5, 0},
    {0xE9, (uint8_t []){0x40, 0x84, 0x65, 0x30, 0xC0, 0x00, 0xFF, 0x00, 0x88}, 9, 0},
    {0xEA, (uint8_t []){0x03, 0x22, 0x18, 0xE2, 0x04, 0x00, 0x00}, 7, 0},
    {0xEC, (uint8_t []){0x48}, 1, 0},
    {0xF2, (uint8_t []){0x00, 0x00}, 2, 0},
    {0xF5, (uint8_t []){0xBB}, 1, 0},

    {0x36, (uint8_t []){0x00}, 1, 0},
    {0x3A, (uint8_t []){0x05}, 1, 0},

    {0xE4, (uint8_t []){0x00, 0x0B, 0x11, 0x03, 0x10, 0x06, 0x37, 0x36, 0x4C, 0x02, 0x0B, 0x0A, 0x2D, 0x34, 0x0D}, 15, 0},
    {0xE5, (uint8_t []){0x00, 0x0B, 0x11, 0x04, 0x0F, 0x06, 0x37, 0x45, 0x4C, 0x02, 0x0A, 0x0A, 0x2D, 0x34, 0x0D}, 15, 0},

    /* According to vendor sequence:
       WriteCom(0x29);
       WriteCom(0x11);
       Delayms(120);
       WriteCom(0x29);
       WriteCom(0x2c);
       We'll preserve the order but mark the 0x11 with delay flag (0x80). */
    {0x29, (uint8_t []){0x00}, 0, 0},
    {0x11, (uint8_t []){0x00}, 0x80, 0},
    {0x29, (uint8_t []){0x00}, 0, 0},
    {0x2C, (uint8_t []){0x00}, 0, 0},

    {0, (uint8_t []){0x00}, 0xff, 0},
};

// Local single-color LED implementation for Carlos S3 board.
// Active low: gpio low = LED on.
class CarlosS3Led : public Led {
public:
    CarlosS3Led(gpio_num_t gpio) : gpio_(gpio), blinking_(false) {
        gpio_set_direction(gpio_, GPIO_MODE_OUTPUT);
        // Ensure LED is off by default (active low -> high level)
        gpio_set_level(gpio_, 1);
        // Start in boot blink mode (slow blink) so LED indicates startup immediately
        StartBlink();
        // Create blink task
        xTaskCreate([](void* arg){
            static_cast<CarlosS3Led*>(arg)->BlinkTask();
        }, "carlos3_led", 2048, this, 10, &blink_task_);
    }

    virtual ~CarlosS3Led() {
        if (blink_task_) {
            vTaskDelete(blink_task_);
            blink_task_ = nullptr;
        }
        // turn off
        gpio_set_level(gpio_, 1);
    }

    void OnStateChanged() override {
        // Ensure breathing is stopped when reacting to normal state changes
        if (is_breathing_.load()) {
            StopBreathing();
        }
        auto state = Application::GetInstance().GetDeviceState();
        switch (state) {
            case kDeviceStateStarting:
                // during startup keep slow blinking to indicate boot
                StartBlink();
                break;
            case kDeviceStateListening:
                // steady on when listening
                StopBlink();
                TurnOn();
                break;
            case kDeviceStateSpeaking:
                // slow blink when speaking
                StartBlink();
                break;
            case kDeviceStateIdle:
                // idle -> off
                StopBlink();
                TurnOff();
                break;
            default:
                // other states -> keep off
                StopBlink();
                TurnOff();
                break;
        }
    }
    // Short flash via public method (non-blocking): used by board when entering sleep
    void ShortFlash() {
        // spawn a transient task to perform the flash so callback context isn't blocked
        xTaskCreate([](void* arg) {
            CarlosS3Led* self = static_cast<CarlosS3Led*>(arg);
            // pause ongoing modes
            self->StopBlink();
            self->is_breathing_.store(false);
            // flash on
            self->TurnOn();
            vTaskDelay(pdMS_TO_TICKS(300));
            // restore according to current application state
            self->OnStateChanged();
            vTaskDelete(NULL);
        }, "led_shortflash", 1024, this, 10, NULL);
    }

    // Public wrapper to start slow boot blinking from board code
    void StartBootBlink() {
        StartBlink();
    }
    void StopBootBlink() {
        StopBlink();
    }

    void SetSleepMode(bool /*enabled*/) override {
        // This method will be called by board to enter/exit sleep mode.
        // When enabled==true -> start breathing; when false -> stop breathing.
        // Because we cannot change the signature here, we'll use the Application state
        // caller will call GetLed()->SetSleepMode(true/false) via a cast to CarlosS3Led.
        // No-op here; real calls are routed through StartBreathing/StopBreathing.
    }

    // Expose breathing control so board can call StartBreathing/StopBreathing
    void StartBreathing() {
        StopBlink();
        is_breathing_.store(true);
        breath_value_ = 0;
        breath_step_ = 2;
    }
    void StopBreathing() {
        is_breathing_.store(false);
        TurnOff();
    }

private:
    gpio_num_t gpio_;
    TaskHandle_t blink_task_ = nullptr;
    std::atomic<bool> blinking_;
    std::atomic<bool> is_breathing_{false};
    const TickType_t on_ms_ = pdMS_TO_TICKS(500);
    const TickType_t off_ms_ = pdMS_TO_TICKS(500);
    // breathing parameters
    int breath_value_ = 0; // 0..100
    int breath_step_ = 2; // change per cycle
    const TickType_t breath_period_ms_ = 20; // pwm period in ms

    void StartBlink() {
        blinking_.store(true);
    }
    void StopBlink() {
        blinking_.store(false);
    }
    void TurnOn() {
        // active low
        gpio_set_level(gpio_, 0);
    }
    void TurnOff() {
        gpio_set_level(gpio_, 1);
    }

    void BlinkTask() {
        const TickType_t chunk = pdMS_TO_TICKS(50);
        while (true) {
            if (blinking_.load()) {
                // blink: on then off, but re-check blinking_ during delays to avoid races
                TurnOn();
                // wait in small chunks and break early if blinking_ cleared
                for (TickType_t waited = 0; waited < on_ms_; waited += chunk) {
                    vTaskDelay(chunk);
                    if (!blinking_.load()) break;
                }
                if (!blinking_.load()) {
                    // blinking stopped while we were in ON period; let OnStateChanged decide final state
                    continue;
                }
                TurnOff();
                for (TickType_t waited = 0; waited < off_ms_; waited += chunk) {
                    vTaskDelay(chunk);
                    if (!blinking_.load()) break;
                }
                // loop continues; if blinking_ cleared during OFF period, next iteration will hit else branch
            } else if (is_breathing_.load()) {
                // breathing mode using simple software PWM over breath_period
                // breath_value_ ranges 0..100
                if (breath_value_ < 0) breath_value_ = 0;
                if (breath_value_ > 100) breath_value_ = 100;
                int on_ms = (breath_value_ * (int)breath_period_ms_) / 100;
                int off_ms = (int)breath_period_ms_ - on_ms;
                if (on_ms > 0) {
                    gpio_set_level(gpio_, 0);
                    vTaskDelay(pdMS_TO_TICKS(on_ms));
                }
                if (off_ms > 0) {
                    gpio_set_level(gpio_, 1);
                    vTaskDelay(pdMS_TO_TICKS(off_ms));
                }
                // advance breath_value_
                breath_value_ += breath_step_;
                if (breath_value_ >= 100) {
                    breath_value_ = 100;
                    breath_step_ = -breath_step_;
                } else if (breath_value_ <= 0) {
                    breath_value_ = 0;
                    breath_step_ = -breath_step_;
                }
            } else {
                // sleep lightly to reduce CPU usage but still responsive
                vTaskDelay(pdMS_TO_TICKS(200));
            }
        }
    }
};

class Pmic : public Axp173 {
public:
    Pmic(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : Axp173(i2c_bus, addr)
    {
        WriteReg(0x12, 0b00000111);        // REG 12H: 电源输出控制 7保留/6EXTEN关闭/5保留/4 DC-DC2关闭/3 LDO3关闭/2 LDO2开启/1 LDO4开启/0 DC-DC1开启
        WriteReg(0x26, (3300 - 700) / 25); // REG 26H: DC-DC1输出电压设置 7-6保留/6-0 Bit6-Bit0 3.3V
        WriteReg(0x27, (3300 - 700) / 25); // REG 27H: LDO4输出电压设置  7-6保留/6-0 Bit6-Bit0 3.3V
        WriteReg(0x28, 0b10101010);        // REG 28H: LDO23输出电压设置2.8V
        WriteReg(0x33, 0b11000100);        // REG 33H: 充电控制1 4.2V 450mA
        WriteReg(0x36, 0b01101100);        // REG 36H: PEK按键参数设置短按开机，长按4s关机
        //WriteReg(0x10, 0b00000000);        // REG 10H: EXTEN 做为音频使能控制，初始时关闭
        //写一遍默认值避免遇到定制芯片
        WriteReg(0x30, 0b01001000);        // REG 30H: VBUS-IPSOUT通路管理
        WriteReg(0x31, 0b00000001);        // REG 31H: VOFF关机电压设置2.7V
        WriteReg(0x32, 0b01000000);        // REG 32H: 关机设置、电池检测以及CHGLED管脚控制
        WriteReg(0x3A, 0x68);              // REG 3AH: APS 低电级别1
        WriteReg(0x3B, 0x5F);              // REG 3AH: APS 低电级别2
        WriteReg(0x84, 0b00110100);        // REG 84H: ADC采样速率设置，TS管脚控制 
        WriteReg(0x8A, 0b00000000);        // REG 8AH: 定时器控制  
        WriteReg(0x8B, 0b00000000);        // REG 8BH: VBUS管脚监测SRP功能控制
        WriteReg(0x8F, 0b00000100);        // REG 8FH: 过温关机等功能设置0b00000100开启
        WriteReg(0x40, 0b11011110);        // REG 40H: IRQ使能1
        WriteReg(0x41, 0b11111111);        // REG 41H: IRQ使能2
        WriteReg(0x42, 0b10111011);        // REG 42H: IRQ使能3
        WriteReg(0x43, 0b11110011);        // REG 42H: IRQ使能4
    }

    // 公开读取reg46的方法
    uint8_t ReadIrqReg46() { return Axp173::ReadReg(0x46); }
};

class CustomAudioCodec : public BoxAudioCodec {
public:
    CustomAudioCodec(i2c_master_bus_handle_t i2c_bus)
        : BoxAudioCodec(i2c_bus,
                        AUDIO_INPUT_SAMPLE_RATE,
                        AUDIO_OUTPUT_SAMPLE_RATE,
                        AUDIO_I2S_GPIO_MCLK,
                        AUDIO_I2S_GPIO_BCLK,
                        AUDIO_I2S_GPIO_WS,
                        AUDIO_I2S_GPIO_DOUT,
                        AUDIO_I2S_GPIO_DIN,
                        GPIO_NUM_NC, // 实际功放由AXP173 EXTEN控制
                        AUDIO_CODEC_ES8311_ADDR,
                        AUDIO_CODEC_ES7210_ADDR,
                        AUDIO_INPUT_REFERENCE) {}

    virtual void EnableOutput(bool enable) override {
        BoxAudioCodec::EnableOutput(enable);
        // 直接控制AXP173 EXTEN
        if (g_pmic_ptr) {
            g_pmic_ptr->SetExten(enable ? 1 : 0);
        }
    }
};

class CarlosS3Board : public WifiBoard
{
private:
    i2c_master_bus_handle_t i2c_bus_;
    Pmic* pmic_ = nullptr;
    Button boot_button_;
    LcdDisplay* display_;
    PowerSaveTimer* power_save_timer_;

    // 电池供电时定时自动关机，节省电量
    void InitializePowerSaveTimer() {
        // 从持久化存储读取设置
        Settings settings("powersave", true);
        bool enabled = settings.GetBool("enabled", true);
        int sleep_timeout = settings.GetInt("sleep_to", 600);  // 休眠时间（秒）
        int shutdown_timeout = settings.GetInt("shut_to", -1);  // 关机时间（秒）

        // 参数：CPU频率(MHz), 休眠时间(秒), 关机时间(秒)
        power_save_timer_ = new PowerSaveTimer(120, sleep_timeout, shutdown_timeout);
        power_save_timer_->OnEnterSleepMode([this]() {
            ESP_LOGI(TAG, "节能休眠");
            auto display = GetDisplay();
            display->SetChatMessage("system", "");
            display->SetEmotion("sleepy");
            GetBacklight()->SetBrightness(10);
            // Short flash LED via public API when entering sleep
            {
                auto cs_led = static_cast<CarlosS3Led*>(GetLed());
                if (cs_led) cs_led->ShortFlash();
            }
        });
        power_save_timer_->OnExitSleepMode([this]() {
            auto display = GetDisplay();
            display->SetChatMessage("system", "");
            display->SetEmotion("neutral");
            GetBacklight()->RestoreBrightness();
            // Restore LED according to current state
            {
                auto cs_led = static_cast<CarlosS3Led*>(GetLed());
                if (cs_led) cs_led->OnStateChanged();
            }
        });
        power_save_timer_->OnShutdownRequest([this]() {
            ESP_LOGI(TAG, "节能关机");
            pmic_->PowerOff();
        });
        // 设置节能定时器启用状态
        power_save_timer_->SetEnabled(enabled);
    }

    // I2C初始化
    void InitializeI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = (i2c_port_t)1,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

    void InitializeAxp173()
    {
        ESP_LOGI(TAG, "Init AXP173");
        pmic_ = new Pmic(i2c_bus_, 0x34);
        g_pmic_ptr = pmic_;
    }
    // SPI初始化（用于显示屏）
    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_MOSI_PIN;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_CLK_PIN;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    // 显示屏初始化
    void InitializeIli9341Display() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;
        // 液晶屏控制IO初始化
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = DISPLAY_SPI_MODE;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io));

        // 初始化液晶屏驱动芯片ILI9341
        ESP_LOGD(TAG, "Install LCD driver");

       const ili9341_vendor_config_t vendor_config = {
            .init_cmds = &vendor_specific_init[0],
            .init_cmds_size = sizeof(vendor_specific_init) / sizeof(ili9341_lcd_init_cmd_t),
        };
        
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RST_PIN;
        panel_config.rgb_ele_order = DISPLAY_RGB_ORDER;
        panel_config.flags.reset_active_high = 0, // 复位引脚低电平有效
        panel_config.color_space = ESP_LCD_COLOR_SPACE_BGR; // RGB
        panel_config.bits_per_pixel = 16;
        panel_config.vendor_config = (void *)&vendor_config; // 使用自定义的初始化命令
        ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(panel_io, &panel_config, &panel));

        esp_lcd_panel_reset(panel);

        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, DISPLAY_INVERT_COLOR);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);

        display_ = new SpiLcdDisplay(panel_io, panel,
                                    DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    // 按钮初始化
    void InitializeButtons() {

        // 配置 GPIO
        gpio_config_t io_conf = {
            .pin_bit_mask = 1ULL << BUILTIN_LED_GPIO,  // 设置需要配置的 GPIO 引脚
            .mode = GPIO_MODE_OUTPUT,           // 设置为输出模式
            .pull_up_en = GPIO_PULLUP_DISABLE,  // 禁用上拉
            .pull_down_en = GPIO_PULLDOWN_DISABLE,  // 禁用下拉
            .intr_type = GPIO_INTR_DISABLE      // 禁用中断
        };
        gpio_config(&io_conf);  // 应用配置

        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting && !WifiStation::GetInstance().IsConnected()) {
                ResetWifiConfiguration();
            }
            //gpio_set_level(BUILTIN_LED_GPIO, 0);
            app.ToggleChatState(); 
        });

#if CONFIG_USE_DEVICE_AEC
        boot_button_.OnDoubleClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateIdle) {
                app.SetAecMode(app.GetAecMode() == kAecOff ? kAecOnDeviceSide : kAecOff);
            }
        });
#endif

        // 右按钮音量+ 无

        // 音量- 无
    }

public:
    // 构造函数
    CarlosS3Board() : boot_button_(BOOT_BUTTON_GPIO) {
        InitializeI2c();
        InitializeAxp173();
        InitializePowerSaveTimer();
        InitializeSpi();
        InitializeIli9341Display();
        InitializeButtons();
        RegisterCarlosS3McpTools(*this);
        GetBacklight()->RestoreBrightness();
        // Start boot blink to indicate system is powering up
        {
            auto cs_led = static_cast<CarlosS3Led*>(GetLed());
            if (cs_led) cs_led->StartBootBlink();
        }
    }

    // 获取音频编码器
    virtual AudioCodec* GetAudioCodec() override {
        static AudioCodec* audio_codec = nullptr;
        if (!audio_codec) {
            // 等待音频编解码器上电稳定后再初始化，避免刚上电立即访问I2C导致NACK
            vTaskDelay(pdMS_TO_TICKS(120));
            audio_codec = new CustomAudioCodec(i2c_bus_);
        }
        return audio_codec;
    }
 
    // 获取显示屏
    virtual Display *GetDisplay() override {
        return display_;
    }
    // 获取背光控制
    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }

    // 获取LED
    virtual Led* GetLed() override {
        static CarlosS3Led led(BUILTIN_LED_GPIO);
        return &led;
    }

    // 获取pmic指针
    Pmic* GetPmic() { return pmic_; }

    // 获取PowerSaveTimer指针
    virtual PowerSaveTimer* GetPowerSaveTimer() override
    {
        return power_save_timer_;
    }
    // 更新电量与控制休眠
    virtual bool GetBatteryLevel(int &level, bool& charging, bool& discharging) override {
        //static bool last_discharging = false;
        charging = pmic_->IsCharging(); // 判断是否正在充电
        discharging = pmic_->IsDischarging(); // 判断是否正在放电
        if (discharging == false && power_save_timer_->IsEnabled())
        {
            //power_save_timer_->SetEnabled(discharging);
            power_save_timer_->WakeUp();
            //ESP_LOGI(TAG, "未处于放电状态且节能定时器启用，阻止休眠");
            //last_discharging = discharging;
        }

        level = pmic_->GetBatteryLevel();
        //ESP_LOGI(TAG, "Battery: level=%d%%, charging=%d, discharging=%d, timer_enabled=%d", level, charging, discharging, power_save_timer_->IsEnabled());
        return true;
    }

    virtual void SetPowerSaveMode(bool enabled) override {
        if (!enabled) {
            power_save_timer_->WakeUp();
        }
        WifiBoard::SetPowerSaveMode(enabled);
        //ESP_LOGI(TAG, "WakeUp WifiBoard: enabled=%d", enabled);
    }
    // Provide a board-level soft power off hook used by centralized MCP tools
    virtual void SoftPowerOff() override {
        if (pmic_) {
            pmic_->PowerOff();
        }
    }
};

DECLARE_BOARD(CarlosS3Board);