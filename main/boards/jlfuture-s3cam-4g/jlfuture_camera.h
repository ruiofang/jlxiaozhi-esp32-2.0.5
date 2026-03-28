#pragma once

#include <memory>
#include <string>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_video_init.h"

#include "esp32_camera.h"

class PowerManagedCamera : public Camera {
public:
    PowerManagedCamera(i2c_master_bus_handle_t i2c_bus,
                       const esp_cam_ctlr_dvp_pin_config_t &dvp_pin,
                       gpio_num_t reset_pin,
                       gpio_num_t pwdn_pin,
                       uint32_t xclk_freq,
                       uint32_t sccb_freq);
    ~PowerManagedCamera() override;

    void SetExplainUrl(const std::string &url, const std::string &token) override;
    bool Capture() override;
    bool SetHMirror(bool enabled) override;
    bool SetVFlip(bool enabled) override;
    std::string Explain(const std::string &question) override;

private:
    bool EnsureCamera();
    void PowerDown();

    i2c_master_bus_handle_t i2c_bus_;
    esp_cam_ctlr_dvp_pin_config_t dvp_pin_config_;
    gpio_num_t reset_pin_;
    gpio_num_t pwdn_pin_;
    uint32_t xclk_freq_;
    uint32_t sccb_freq_;
    esp_video_init_sccb_config_t sccb_config_ = {};
    esp_video_init_dvp_config_t dvp_config_ = {};
    esp_video_init_config_t video_config_ = {};
    std::unique_ptr<Esp32Camera> camera_;
    std::string explain_url_;
    std::string explain_token_;
    bool vflip_configured_ = false;
    bool vflip_enabled_ = false;
    bool hmirror_configured_ = false;
    bool hmirror_enabled_ = false;
};
