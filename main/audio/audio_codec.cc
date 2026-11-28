#include "audio_codec.h"
#include "board.h"
#include "settings.h"

#include <esp_log.h>
#include <cstring>
#include <driver/i2s_common.h>

#define TAG "AudioCodec"

AudioCodec::AudioCodec() {
}

AudioCodec::~AudioCodec() {
}

void AudioCodec::OutputData(std::vector<int16_t>& data) {
    Write(data.data(), data.size());
}

bool AudioCodec::InputData(std::vector<int16_t>& data) {
    int samples = Read(data.data(), data.size());
    if (samples > 0) {
        return true;
    }
    return false;
}

void AudioCodec::Start() {
    Settings settings("audio", false);
    output_volume_ = settings.GetInt("output_volume", output_volume_);
    if (output_volume_ <= 0) {
        ESP_LOGW(TAG, "Output volume value (%d) is too small, setting to default (10)", output_volume_);
        output_volume_ = 10;
    }

    // 保存原始输出采样率，音乐播放结束后需要恢复
    if (original_output_sample_rate_ == 0) {
        original_output_sample_rate_ = output_sample_rate_;
        ESP_LOGI(TAG, "Saved original output sample rate: %d Hz", original_output_sample_rate_);
    }

    ESP_LOGI(TAG, "Audio codec started");
}

void AudioCodec::SetOutputVolume(int volume) {
    output_volume_ = volume;
    ESP_LOGI(TAG, "Set output volume to %d", output_volume_);
    
    Settings settings("audio", true);
    settings.SetInt("output_volume", output_volume_);
}

void AudioCodec::SetInputGain(float gain) {
    input_gain_ = gain;
    ESP_LOGI(TAG, "Set input gain to %.1f", input_gain_);
}

void AudioCodec::EnableInput(bool enable) {
    if (enable == input_enabled_) {
        return;
    }
    input_enabled_ = enable;
    ESP_LOGI(TAG, "Set input enable to %s", enable ? "true" : "false");
}

void AudioCodec::EnableOutput(bool enable) {
    if (enable == output_enabled_) {
        return;
    }
    output_enabled_ = enable;
    ESP_LOGI(TAG, "Set output enable to %s", enable ? "true" : "false");
}

bool AudioCodec::SetOutputSampleRate(int sample_rate) {
    // -1 表示恢复到启动时保存的原始采样率
    if (sample_rate == -1) {
        if (original_output_sample_rate_ <= 0) {
            ESP_LOGW(TAG, "Original sample rate not available, cannot reset");
            return false;
        }
        sample_rate = original_output_sample_rate_;
        ESP_LOGI(TAG, "Resetting to original output sample rate: %d Hz", sample_rate);
    }

    if (sample_rate <= 0 || sample_rate > 192000) {
        ESP_LOGE(TAG, "Invalid sample rate: %d", sample_rate);
        return false;
    }

    if (output_sample_rate_ == sample_rate) {
        return true;
    }

    if (tx_handle_ == nullptr) {
        // 部分 codec 通过外部 I2C 设备控制采样率，这里只更新内部记录
        output_sample_rate_ = sample_rate;
        return true;
    }

    ESP_LOGI(TAG, "Changing output sample rate from %d to %d Hz (output_enabled=%d)",
             output_sample_rate_, sample_rate, (int)output_enabled_);

    // 记录切换前的通道状态：省电可能已关闭输出，切换采样率后必须恢复原状，
    // 否则 output_enabled_ 标志与 I2S 通道实际状态不一致，后续 EnableOutput(true)
    // 会对已 enable 的通道再次 enable，触发 ESP_ERR_INVALID_STATE 导致崩溃。
    bool was_enabled = output_enabled_;

    auto disable_ret = i2s_channel_disable(tx_handle_);
    if (disable_ret != ESP_OK && disable_ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Failed to disable I2S TX channel: %s", esp_err_to_name(disable_ret));
    }

    i2s_std_clk_config_t clk_cfg;
    memset(&clk_cfg, 0, sizeof(clk_cfg));
    clk_cfg.sample_rate_hz = static_cast<uint32_t>(sample_rate);
    clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
    clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

    esp_err_t ret = i2s_channel_reconfig_std_clock(tx_handle_, &clk_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to change sample rate to %d Hz: %s", sample_rate,
                 esp_err_to_name(ret));
    }

    // 只恢复切换前的状态：原本关闭就保持关闭，原本开启才重新 enable。
    if (was_enabled) {
        esp_err_t enable_ret = i2s_channel_enable(tx_handle_);
        if (enable_ret != ESP_OK && enable_ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "Failed to enable I2S TX channel: %s", esp_err_to_name(enable_ret));
        }
    }

    if (ret != ESP_OK) {
        return false;
    }

    output_sample_rate_ = sample_rate;
    ESP_LOGI(TAG, "Successfully changed output sample rate to %d Hz (output_enabled=%d)",
             sample_rate, (int)output_enabled_);
    return true;
}
