#include "jlfuture_camera.h"

#include <stdexcept>

#include "esp_log.h"

static const char *CAMERA_TAG = "PowerManagedCamera";

PowerManagedCamera::PowerManagedCamera(i2c_master_bus_handle_t i2c_bus,
                                       const esp_cam_ctlr_dvp_pin_config_t &dvp_pin,
                                       gpio_num_t reset_pin,
                                       gpio_num_t pwdn_pin,
                                       uint32_t xclk_freq,
                                       uint32_t sccb_freq)
    : i2c_bus_(i2c_bus),
      dvp_pin_config_(dvp_pin),
      reset_pin_(reset_pin),
      pwdn_pin_(pwdn_pin),
      xclk_freq_(xclk_freq),
      sccb_freq_(sccb_freq) {
    sccb_config_.init_sccb = false;
    sccb_config_.i2c_handle = i2c_bus_;
    sccb_config_.freq = sccb_freq_;
    dvp_config_.sccb_config = sccb_config_;
    dvp_config_.reset_pin = reset_pin_;
    dvp_config_.pwdn_pin = pwdn_pin_;
    dvp_config_.dvp_pin = dvp_pin_config_;
    dvp_config_.xclk_freq = xclk_freq_;
    video_config_.dvp = &dvp_config_;

    if (pwdn_pin_ >= 0) {
        gpio_config_t conf = {};
        conf.pin_bit_mask = 1ULL << pwdn_pin_;
        conf.mode = GPIO_MODE_OUTPUT;
        conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
        conf.pull_up_en = GPIO_PULLUP_DISABLE;
        gpio_config(&conf);
        gpio_set_level(pwdn_pin_, 1);
    }
}

PowerManagedCamera::~PowerManagedCamera() {
    PowerDown();
}

void PowerManagedCamera::SetExplainUrl(const std::string &url, const std::string &token) {
    explain_url_ = url;
    explain_token_ = token;
    if (camera_) {
        camera_->SetExplainUrl(url, token);
    }
}

bool PowerManagedCamera::Capture() {
    if (!EnsureCamera()) {
        return false;
    }
    bool ok = camera_->Capture();
    if (!ok) {
        PowerDown();
    }
    return ok;
}

bool PowerManagedCamera::SetHMirror(bool enabled) {
    hmirror_configured_ = true;
    hmirror_enabled_ = enabled;
    if (camera_) {
        return camera_->SetHMirror(enabled);
    }
    return true;
}

bool PowerManagedCamera::SetVFlip(bool enabled) {
    vflip_configured_ = true;
    vflip_enabled_ = enabled;
    if (camera_) {
        return camera_->SetVFlip(enabled);
    }
    return true;
}

std::string PowerManagedCamera::Explain(const std::string &question) {
    if (!camera_) {
        throw std::runtime_error("摄像头未初始化");
    }
    try {
        auto result = camera_->Explain(question);
        PowerDown();
        return result;
    } catch (...) {
        PowerDown();
        throw;
    }
}

bool PowerManagedCamera::EnsureCamera() {
    if (camera_) {
        return true;
    }

    sccb_config_.i2c_handle = i2c_bus_;
    sccb_config_.freq = sccb_freq_;
    dvp_config_.sccb_config = sccb_config_;
    dvp_config_.reset_pin = reset_pin_;
    dvp_config_.pwdn_pin = pwdn_pin_;
    dvp_config_.dvp_pin = dvp_pin_config_;
    dvp_config_.xclk_freq = xclk_freq_;
    video_config_.dvp = &dvp_config_;

    camera_ = std::make_unique<Esp32Camera>(video_config_);
    if (!camera_) {
        ESP_LOGE(CAMERA_TAG, "创建摄像头实例失败");
        return false;
    }

    if (!explain_url_.empty()) {
        camera_->SetExplainUrl(explain_url_, explain_token_);
    }
    if (vflip_configured_ && !camera_->SetVFlip(vflip_enabled_)) {
        ESP_LOGE(CAMERA_TAG, "设置垂直翻转失败");
        PowerDown();
        return false;
    }
    if (hmirror_configured_ && !camera_->SetHMirror(hmirror_enabled_)) {
        ESP_LOGE(CAMERA_TAG, "设置水平镜像失败");
        PowerDown();
        return false;
    }

    return true;
}

void PowerManagedCamera::PowerDown() {
    if (camera_) {
        camera_.reset();
    }
    if (pwdn_pin_ >= 0) {
        gpio_set_direction(pwdn_pin_, GPIO_MODE_OUTPUT);
        gpio_set_level(pwdn_pin_, 1);
    }
}
