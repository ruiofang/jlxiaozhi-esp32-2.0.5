#include "wifi_board.h"
#include "dual_network_board.h"
#include "codecs/box_audio_codec.h"
#include "display/lcd_display.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "i2c_device.h"
#include "jlfuture_camera.h"

#include <esp_log.h>
#include <esp_lcd_panel_vendor.h>
#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <wifi_station.h>
#include <esp_lvgl_port.h>
#include <lvgl.h>
#include <string>

#include "axp173.h"
#include "led/single_led.h"
#include "power_save_timer.h"
#include "settings.h"
#include "assets/lang_config.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "mcp_tools.h"

// 全局pmic指针定义，供功放/电源等全局控制使用
Axp173* g_pmic_ptr = nullptr;

// 前向声明
class JLfutureS3CamBoard;

// 全局事件队列
static QueueHandle_t axp173_evt_queue = nullptr;

// ISR回调
static void IRAM_ATTR axp173_irq_isr_handler(void* arg) {
    uint32_t gpio_num = (uint32_t)arg;
    xQueueSendFromISR(axp173_evt_queue, &gpio_num, NULL);
}

// 任务处理函数声明（实现放到类定义后）
static void axp173_irq_task(void* arg);

#define TAG "JLfutureS3CamBoard"

LV_FONT_DECLARE(font_puhui_basic_20_4);
LV_FONT_DECLARE(font_awesome_20_4);

class Pmic : public Axp173 {
public:
    Pmic(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : Axp173(i2c_bus, addr)
    {
        WriteReg(0x12, 0b00000111);        // REG 12H: 电源输出控制 7保留/6EXTEN关闭/5保留/4 DC-DC2关闭/3 LDO3关闭/2 LDO2开启/1 LDO4开启/0 DC-DC1开启
        WriteReg(0x26, (3300 - 700) / 25); // REG 26H: DC-DC1输出电压设置 7-6保留/6-0 Bit6-Bit0 3.3V
        WriteReg(0x27, (3300 - 700) / 25); // REG 27H: LDO4输出电压设置  7-6保留/6-0 Bit6-Bit0 3.3V
        WriteReg(0x28, 0b10101010);        // REG 28H: LDO23输出电压设置2.8V
        WriteReg(0x33, 0b11001000);        // REG 33H: 充电控制1 4.2V 780mA
        WriteReg(0x36, 0b01101100);        // REG 36H: PEK按键参数设置短按开机，长按4s关机，VBUS插入自动开机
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
        ESP_LOGI(TAG, "AXP173电源配置完成");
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

class JLfutureS3CamBoard : public DualNetworkBoard
{
private:
    i2c_master_bus_handle_t i2c_bus_;
    Pmic* pmic_ = nullptr;
    Button boot_button_;
    Button volume_up_button_;
    LcdDisplay* display_;
    PowerSaveTimer* power_save_timer_;
    PowerManagedCamera* camera_ = nullptr;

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
            GetBacklight()->SetBrightness(0);
            auto single_led = static_cast<SingleLed*>(GetLed());
            if (single_led) {
                single_led->SetSleepMode(true); // 使用专门的呼吸灯模式
            }
        });
        power_save_timer_->OnExitSleepMode([this]() {
            auto display = GetDisplay();
            display->SetChatMessage("system", "");
            display->SetEmotion("neutral");
            GetBacklight()->RestoreBrightness();
            auto single_led = static_cast<SingleLed*>(GetLed());
            if (single_led) {
                single_led->OnStateChanged(); // 重新设置LED状态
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
        // 新增：打印AXP173中断状态寄存器
        pmic_->PrintIrqStatusRegs();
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
    // 按钮初始化
    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                // 在启动状态时，可以切换网络类型
                SwitchNetworkType();
                return; // 切换网络类型后直接返回，不执行聊天状态切换
            }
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

        // 右按钮音量+
        volume_up_button_.OnClick([this]() {
            power_save_timer_->WakeUp();
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 10;
            if (volume > 100) {
                volume = 100;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });
        
        // 长按右按钮静音
        volume_up_button_.OnLongPress([this]() {
            power_save_timer_->WakeUp();
            GetAudioCodec()->SetOutputVolume(0);
            GetDisplay()->ShowNotification(Lang::Strings::MUTED); 
        });
        // 音量-，由AXP173中断处理
    }

    // 显示屏初始化
    void InitializeSt7789Display() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;
        // 液晶屏控制IO初始化
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = DISPLAY_SPI_MODE;
        io_config.pclk_hz = 80 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io));

        // 初始化液晶屏驱动芯片ST7789
        ESP_LOGD(TAG, "Install LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RST_PIN;
        panel_config.rgb_ele_order = DISPLAY_RGB_ORDER;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel));

        esp_lcd_panel_reset(panel);

        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, DISPLAY_INVERT_COLOR);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        // 创建显示屏对象
        display_ = new SpiLcdDisplay(panel_io, panel,
                                    DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    void InitializeCamera() {
        static esp_cam_ctlr_dvp_pin_config_t dvp_pin_config = {
            .data_width = CAM_CTLR_DATA_WIDTH_8,
            .data_io = {
                [0] = CAMERA_PIN_D0,
                [1] = CAMERA_PIN_D1,
                [2] = CAMERA_PIN_D2,
                [3] = CAMERA_PIN_D3,
                [4] = CAMERA_PIN_D4,
                [5] = CAMERA_PIN_D5,
                [6] = CAMERA_PIN_D6,
                [7] = CAMERA_PIN_D7,
            },
            .vsync_io = CAMERA_PIN_VSYNC,
            .de_io = CAMERA_PIN_HREF,
            .pclk_io = CAMERA_PIN_PCLK,
            .xclk_io = CAMERA_PIN_XCLK,
        };

        esp_video_init_sccb_config_t sccb_config = {
            .init_sccb = false,  // 不初始化新的 SCCB，使用现有的 I2C 总线
            .i2c_handle = i2c_bus_,  // 使用现有的 I2C 总线句柄
            .freq = 100000,
        };

        camera_ = new PowerManagedCamera(i2c_bus_, dvp_pin_config, CAMERA_PIN_RESET, CAMERA_PIN_PWDN, XCLK_FREQ_HZ, sccb_config.freq);
    }

public:
    // 构造函数
    JLfutureS3CamBoard() : DualNetworkBoard(Module_4G_TX_PIN, Module_4G_RX_PIN),
                           boot_button_(BOOT_BUTTON_GPIO),
                           volume_up_button_(VOLUME_UP_BUTTON_GPIO) {
        InitializeI2c();
        InitializeAxp173();
        InitializePowerSaveTimer();
        InitializeSpi();
        InitializeSt7789Display();
        InitializeButtons();
        InitializeCamera();
        RegisterJlfutureS3CamMcpTools(*this);
        GetBacklight()->RestoreBrightness();

        // 新增：初始化AXP173 IRQ GPIO
        gpio_config_t io_conf = {};
        io_conf.intr_type = GPIO_INTR_NEGEDGE;
        io_conf.mode = GPIO_MODE_INPUT;
        io_conf.pin_bit_mask = (1ULL << AXP173_IRQ_GPIO);
        io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
        io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
        gpio_config(&io_conf);

        axp173_evt_queue = xQueueCreate(2, sizeof(uint32_t));
        gpio_install_isr_service(0);
        gpio_isr_handler_add((gpio_num_t)AXP173_IRQ_GPIO, axp173_irq_isr_handler, (void*)AXP173_IRQ_GPIO);

        // 创建中断处理任务
        xTaskCreate(axp173_irq_task, "axp173_irq_task", 4096, this, 10, NULL);
    }

    ~JLfutureS3CamBoard() override {
        delete camera_;
    }

    // 获取音频编码器
    virtual AudioCodec* GetAudioCodec() override {
        static AudioCodec* audio_codec = nullptr;
        if (!audio_codec) {
            // 等待音频编解码器上电稳定后再初始化，避免刚上电立即访问I2C导致NACK
            vTaskDelay(pdMS_TO_TICKS(200));
            audio_codec = new CustomAudioCodec(i2c_bus_);
        }
        return audio_codec;
    }

    // 获取LED
    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        return &led;
    }

    // 获取显示屏
    virtual Display* GetDisplay() override {
        return display_;
    }
    // 获取背光控制
    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }
    // 获取摄像头
    virtual Camera* GetCamera() override {
        return camera_;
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
        DualNetworkBoard::SetPowerSaveMode(enabled);
        //ESP_LOGI(TAG, "WakeUp WifiBoard: enabled=%d", enabled);
    }
    // Provide a board-level soft power off hook used by centralized MCP tools
    virtual void SoftPowerOff() override {
        if (pmic_) {
            pmic_->PowerOff();
        }
    }
};

// 任务处理函数实现（放到完整类定义后）
static void axp173_irq_task(void* arg) {
    JLfutureS3CamBoard* board = (JLfutureS3CamBoard*)arg;
    uint32_t io_num;
    while (true) {
        if (xQueueReceive(axp173_evt_queue, &io_num, portMAX_DELAY)) {
            //ESP_LOGI(TAG, "AXP173 IRQ GPIO中断触发，读取寄存器...");
            if (board && board->GetPmic()) {
                // 读取IRQ寄存器（通过新增的public方法）
                uint8_t reg46 = board->GetPmic()->ReadIrqReg46();
                // IRQ22: PEK短按
                if (reg46 & (1 << 1)) {
                    //board->GetPowerSaveTimer()->WakeUp();
                    vTaskDelay(pdMS_TO_TICKS(200));
                    auto* timer = board->GetPowerSaveTimer();
                    if (timer) {
                        timer->WakeUp();
                    }
                        auto codec = board->GetAudioCodec();
                        if (codec) {
                            auto volume = codec->output_volume() - 10;
                            if (volume < 0) {
                                volume = 0;
                            }
                            codec->SetOutputVolume(volume);
                            board->GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
                        }
                }
                // 最后再清除中断标志
                board->GetPmic()->PrintIrqStatusRegs();
            }
        }
    }
}

DECLARE_BOARD(JLfutureS3CamBoard);