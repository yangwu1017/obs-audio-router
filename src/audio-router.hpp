#pragma once

/* 版本号：每次编译改动都递增，方便在 OBS 日志里确认装的是哪一版 */
#define AR_VERSION "v1.6.18"

#include <obs.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct AudioDevice {
	std::string id;
	std::string name;
};

class WasapiRender;

/* 单条轨道（1..6）：把 OBS 混音后的轨道音频推给一块指定设备 */
class TrackChain {
public:
	void push(const float *interleaved, size_t frames);
	/* 回调线程调用：把这一块直接写进设备（不做任何补偿） */
	void writeDirect(const float *interleaved, size_t frames);
	/* 播放线程调用：取走最多 frames 帧，返回实际写入帧数 */
	size_t pull(float *dst, size_t frames);
	bool setDevice(const std::string &deviceId);
	void setEnabled(bool e);
	bool enabled() const { return enabled_.load(); }
	size_t available() const;
	void dropOld(size_t frames);
	std::string deviceId() const;
	void stop();

private:
	mutable std::mutex mutex_;
	std::vector<float> ring_; /* 交织立体声：L R L R */
	size_t read_pos_ = 0;
	size_t write_pos_ = 0;
	size_t filled_ = 0;
	std::string device_id_;
	std::atomic<bool> enabled_{false};

	std::shared_ptr<WasapiRender> render_;
};

class AudioRouter {
public:
	static AudioRouter &instance();

	void start();
	void stop();

	/* 预填充延时档位（毫秒），10/20/40；改档会重启已启用的轨道 */
	void setPrefillMs(int ms);
	int prefillMs() const;

	std::vector<AudioDevice> enumerateDevices();

	TrackChain &track(int idx) { return tracks_[idx]; } /* idx 0..5 */

private:
	TrackChain tracks_[6];
	bool started_ = false;
};

/* 轨道音频回调（OBS 公开接口 obs_add_raw_audio_callback） */
void route_audio_callback(void *param, size_t mix_idx, struct audio_data *data);
//（注：内容由AI生成）
