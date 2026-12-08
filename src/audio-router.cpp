#include "audio-router.hpp"

#include <obs-module.h>
#include <util/platform.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ksmedia.h>
#include <avrt.h>

#pragma comment(lib, "avrt.lib")

/* OBS 全局音频采样率，start() 时读取，用来判断设备是否可比特级直通 */
static int g_mix_rate = 48000;
/* 预填充延时（毫秒），越小延迟越低、越容易欠载 */
static int g_prefill_ms = 20;
/* 负载自适应：检测到缓冲见底就自动抬高水位，最多 +40ms */
static int g_auto_extra_ms = 0;

template<typename T> static void release_com(T *&p)
{
	if (p) {
		p->Release();
		p = nullptr;
	}
}

static std::wstring u2w(const std::string &s)
{
	if (s.empty())
		return {};
	int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
	if (n <= 1)
		return {};
	std::wstring w((size_t)n - 1, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
	return w;
}

static std::string w2u(const wchar_t *w)
{
	if (!w)
		return {};
	int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	if (n <= 1)
		return {};
	std::string s((size_t)n - 1, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
	return s;
}

/* -------- WASAPI 共享模式播放，缓冲 20ms，与 OBS 原生监听同量级 -------- */
class WasapiRender {
public:
	WasapiRender(TrackChain *owner, std::string deviceId)
		: owner_(owner), device_id_(std::move(deviceId))
	{
	}
	~WasapiRender() { stop(); }

	bool start()
	{
		if (running_.load())
			return true;
		stop_flag_ = false;
		thread_ = std::thread([this]() { this->threadMain(); });
		for (int i = 0; i < 100 && !ready_.load() && !failed_.load(); ++i)
			Sleep(10);
		if (!ready_.load()) {
			stop();
			return false;
		}
		return true;
	}

	/* OBS 音频回调线程调用：原样写进设备，不做任何补偿 */
	void writeDirect(const float *lr, size_t frames);

	void stop()
	{
		stop_flag_ = true;
		if (thread_.joinable())
			thread_.join();
		ready_ = false;
	}

private:
	void threadMain();
	void closeDevice();
	bool openDevice();

	TrackChain *owner_;
	std::string device_id_;
	std::atomic<bool> stop_flag_{false};
	std::atomic<bool> running_{false};
	std::atomic<bool> ready_{false};
	std::atomic<bool> failed_{false};
	std::thread thread_;

	IMMDeviceEnumerator *enumr_ = nullptr;
	IMMDevice *device_ = nullptr;
	IAudioClient *client_ = nullptr;
	IAudioRenderClient *render_ = nullptr;
	HANDLE event_ = nullptr;
	WAVEFORMATEX *wfx_ = nullptr;
	UINT32 buffer_frames_ = 0;

	double pos_ = 0.0;
	size_t under_frames = 0;
	float peak_out_ = 0.f;
	size_t clip_frames_ = 0;
	int fade_in_ = 0;
	int clean_win_ = 0;
	size_t over_drop = 0;
	uint64_t last_stat_ = 0;
	float last_l_ = 0.f, last_r_ = 0.f;
	float prev2_l_ = 0.f, prev2_r_ = 0.f;
	bool have_last_ = false;

	/* 直写用的格式信息与统计 */
	std::mutex wmutex_;
	int channels_ = 2;
	int block_align_ = 8;
	int container_ = 4;
	int valid_bits_ = 32;
	bool is_float_ = true;
	UINT32 rate_ = 48000;
	double acc_ = 0.0;
	std::atomic<size_t> skip_blocks_{0};
	std::atomic<uint64_t> wpeak_n_{0};
};

/* 直接把一块音频写进设备：不删、不补、不插值（同采样率时逐样本原样写）。
   缓冲满了就丢掉这一块并计数，绝不为了凑数去改样本。 */
void WasapiRender::writeDirect(const float *lr, size_t frames)
{
	if (!lr || !frames || !render_ || !client_ || !ready_.load())
		return;
	std::lock_guard<std::mutex> lk(wmutex_);

	UINT32 pad = 0;
	if (FAILED(client_->GetCurrentPadding(&pad)))
		return;
	const UINT32 room = buffer_frames_ > pad ? buffer_frames_ - pad : 0;

	size_t out_n = frames;
	const UINT32 mrate = (UINT32)(g_mix_rate > 0 ? g_mix_rate : 48000);
	if (rate_ && rate_ != mrate)
		out_n = (size_t)((double)frames * (double)rate_ / (double)mrate);
	if (out_n == 0 || out_n > room) {
		/* 放不下：整块丢弃，不计入音频（宁可丢一块，也不改样本） */
		++skip_blocks_;
		return;
	}

	BYTE *buf = nullptr;
	if (FAILED(render_->GetBuffer((UINT32)out_n, &buf)) || !buf)
		return;

	const double step = (double)mrate / (double)(rate_ ? rate_ : mrate);
	float peak = 0.f;
	for (size_t i = 0; i < out_n; ++i) {
		float l, r;
		if (step <= 1.0000001 && step >= 0.9999999) {
			const size_t idx = i < frames ? i : frames - 1;
			l = lr[idx * 2 + 0];
			r = lr[idx * 2 + 1];
		} else {
			const double fpos = (double)i * step;
			size_t k = (size_t)fpos;
			if (k >= frames)
				k = frames - 1;
			const size_t k2 = k + 1 < frames ? k + 1 : k;
			const float t = (float)(fpos - (double)k);
			l = lr[k * 2 + 0] + (lr[k2 * 2 + 0] - lr[k * 2 + 0]) * t;
			r = lr[k * 2 + 1] + (lr[k2 * 2 + 1] - lr[k * 2 + 1]) * t;
		}
		const float a = std::max(fabsf(l), fabsf(r));
		if (a > peak)
			peak = a;
		BYTE *frame = buf + i * (size_t)block_align_;
		for (int c = 0; c < channels_; ++c) {
			const float v = (c == 0) ? l : (c == 1 ? r : 0.f);
			BYTE *dst = frame + (size_t)c * (size_t)container_;
			if (is_float_ && container_ == 4) {
				*(float *)dst = v;
			} else if (container_ == 2) {
				*(int16_t *)dst = (int16_t)(v * 32767.f);
			} else if (container_ == 3) {
				const int32_t sv = (int32_t)(v * 8388607.f);
				dst[0] = (BYTE)(sv & 0xFF);
				dst[1] = (BYTE)((sv >> 8) & 0xFF);
				dst[2] = (BYTE)((sv >> 16) & 0xFF);
			} else if (container_ == 4) {
				const float scale = (float)(1u << (valid_bits_ - 1));
				int32_t sv = (int32_t)(v * scale);
				const int shift = 32 - valid_bits_;
				if (shift > 0 && shift < 32)
					sv = (int32_t)((uint32_t)sv << shift);
				*(int32_t *)dst = sv;
			}
		}
	}
	render_->ReleaseBuffer((UINT32)out_n, 0);
	wpeak_n_ = (uint64_t)(peak * 1000.f);

	const uint64_t now = os_gettime_ns();
	if (now - last_stat_ > 12000000000ULL) {
		last_stat_ = now;
		blog(LOG_INFO, "[音频路由] 底噪 %.2f 缓冲 %d/%d 帧 丢弃 %d 块",
		     peak, (int)pad, (int)buffer_frames_, (int)skip_blocks_.load());
	}
}

void WasapiRender::closeDevice()
{
	if (event_) {
		CloseHandle(event_);
		event_ = nullptr;
	}
	release_com(render_);
	if (client_) {
		client_->Stop();
		client_->Release();
		client_ = nullptr;
	}
	release_com(device_);
	release_com(enumr_);
	if (wfx_) {
		CoTaskMemFree(wfx_);
		wfx_ = nullptr;
	}
	buffer_frames_ = 0;
}

bool WasapiRender::openDevice()
{
	HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
				      __uuidof(IMMDeviceEnumerator), (void **)&enumr_);
	if (FAILED(hr) || !enumr_)
		return false;

	if (device_id_.empty())
		hr = enumr_->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
	else
	{
		std::wstring wid = u2w(device_id_);
		hr = enumr_->GetDevice(wid.c_str(), &device_);
	}
	if (FAILED(hr) || !device_)
		return false;

	hr = device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)&client_);
	if (FAILED(hr) || !client_)
		return false;

	hr = client_->GetMixFormat(&wfx_);
	if (FAILED(hr) || !wfx_)
		return false;

	{
		int valid = (int)wfx_->wBitsPerSample;
		if (wfx_->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
			const WAVEFORMATEXTENSIBLE *ex =
				reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wfx_);
			if (ex->Samples.wValidBitsPerSample)
				valid = (int)ex->Samples.wValidBitsPerSample;
		}
		blog(LOG_INFO,
		     "[音频路由] 设备格式（" AR_VERSION "）：tag=0x%04X 通道=%d %d位(有效%d位) %dHz 块对齐=%d",
		     (unsigned)wfx_->wFormatTag, (int)wfx_->nChannels,
		     (int)wfx_->wBitsPerSample, valid, (int)wfx_->nSamplesPerSec,
		     (int)wfx_->nBlockAlign);
	}

	event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!event_)
		return false;

	/* 向 WASAPI 申请的缓冲时长：与原生监听/音频监视器同量级（10ms），
	   不额外抬延迟；太小会欠载，太大白加延迟 */
	/* 100ms 设备缓冲：留出时钟差异的余量，由 Windows 音频引擎做采样率/时钟适配，
	   我们只管把每一块原样写进去（同 Audio Monitor 的做法） */
	hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_NOPERSIST,
				 1000000, 1000000, wfx_, nullptr);
	if (FAILED(hr))
		return false;
	if (FAILED(client_->GetBufferSize(&buffer_frames_)))
		return false;
	if (FAILED(client_->GetService(__uuidof(IAudioRenderClient), (void **)&render_)) || !render_)
		return false;
	if (FAILED(client_->Start()))
		return false;

	pos_ = 0.0;
	have_last_ = false;
	fade_in_ = 0;
	under_frames = 0;
	over_drop = 0;
	peak_out_ = 0.f;
	clip_frames_ = 0;
	return true;
}

void WasapiRender::threadMain()
{
	running_ = true;
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);

	/* 向系统申请 "Pro Audio" 线程特性：系统繁忙（切软件、切工作室模式）时优先调度本线程，
	   避免写入被拖延导致断音 */
	DWORD mm_task = 0;
	HANDLE mm_handle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mm_task);
	if (mm_handle) {
		AvSetMmThreadPriority(mm_handle, AV_PRIORITY_CRITICAL);
		blog(LOG_INFO, "[音频路由] 写入线程已申请 Pro Audio 优先级（" AR_VERSION "）");
	} else {
		blog(LOG_WARNING, "[音频路由] 申请 Pro Audio 优先级失败，按普通线程运行");
	}

	/* 设备打开失败（拔线/休眠/被独占）不退出线程，每 3 秒重试一次，
	   插回来就自动恢复，不用重启 OBS */
	int retry_cnt = 0;
	while (!stop_flag_.load()) {
		if (!openDevice()) {
			failed_ = true;
			closeDevice();
			ready_ = false;
			if (stop_flag_.load())
				break;
			/* 每 5 次（约 15 秒）提示一次，避免刷屏 */
			if (++retry_cnt % 5 == 1)
				blog(LOG_WARNING, "[音频路由] 设备打开失败，3 秒后重试");
			for (int i = 0; i < 30 && !stop_flag_.load(); ++i)
				Sleep(100);
			continue;
		}
		failed_ = false;
		ready_ = true;

	/* 通道/格式信息存下来，供"回调直写"使用 */
	const int ch = wfx_->nChannels ? wfx_->nChannels : 2;
	channels_ = ch;
	block_align_ = wfx_->nBlockAlign ? wfx_->nBlockAlign : 4 * ch;
	container_ = wfx_->nBlockAlign && ch ? (int)(wfx_->nBlockAlign / ch) : 4;
	valid_bits_ = (int)wfx_->wBitsPerSample;
	if (valid_bits_ <= 0)
		valid_bits_ = container_ * 8;
	is_float_ = (wfx_->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
		    (wfx_->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
		     reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wfx_)->SubFormat ==
			     KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
	rate_ = wfx_->nSamplesPerSec ? wfx_->nSamplesPerSec : 48000;

	/* 线程只负责把设备打开并保持；音频由 OBS 音频回调直接写入，
	   时钟/采样率差异交给 Windows 音频引擎处理（与 Audio Monitor 相同的做法） */
	while (!stop_flag_.load())
		Sleep(20);

	closeDevice();
	ready_ = false;
	if (stop_flag_.load())
		break;
	/* 运行中出错（设备被拔/独占/格式变化）：稍等后重新打开 */
	for (int i = 0; i < 10 && !stop_flag_.load(); ++i)
		Sleep(100);
	}

	if (mm_handle)
		AvRevertMmThreadCharacteristics(mm_handle);

	running_ = false;
	CoUninitialize();
}
#endif /* _WIN32 */

static constexpr size_t kRingFrames = 48000 * 3; /* 3 秒缓冲 */

void TrackChain::push(const float *interleaved, size_t frames)
{
	if (!interleaved || !frames || !enabled_.load())
		return;
	if (render_)
		render_->writeDirect(interleaved, frames);
}

size_t TrackChain::pull(float *dst, size_t frames)
{
	std::lock_guard<std::mutex> lk(mutex_);
	const size_t n = std::min(frames, filled_);
	for (size_t i = 0; i < n; ++i) {
		dst[i * 2 + 0] = ring_[read_pos_ * 2 + 0];
		dst[i * 2 + 1] = ring_[read_pos_ * 2 + 1];
		read_pos_ = (read_pos_ + 1) % kRingFrames;
	}
	filled_ -= n;
	return n;
}

size_t TrackChain::available() const
{
	std::lock_guard<std::mutex> lk(mutex_);
	return filled_;
}

void TrackChain::dropOld(size_t frames)
{
	std::lock_guard<std::mutex> lk(mutex_);
	const size_t n = std::min(frames, filled_);
	read_pos_ = (read_pos_ + n) % kRingFrames;
	filled_ -= n;
}

std::string TrackChain::deviceId() const
{
	std::lock_guard<std::mutex> lk(mutex_);
	return device_id_;
}

void TrackChain::stop()
{
#if defined(_WIN32)
	if (render_) {
		render_->stop();
		render_.reset();
	}
#endif
	enabled_ = false;
}

void TrackChain::setEnabled(bool e)
{
	if (!e) {
		stop();
		return;
	}
#if defined(_WIN32)
	if (render_)
		return;
	if (device_id_.empty())
		return;
	/* 启动前清空缓冲：换档/换设备会重启轨道，旧残留音频不能带进新一次启动，
	   否则几次切换就会把水位叠到几百毫秒（实测叠到 300ms） */
	{
		std::lock_guard<std::mutex> lk(mutex_);
		std::fill(ring_.begin(), ring_.end(), 0.f);
		read_pos_ = 0;
		write_pos_ = 0;
		filled_ = 0;
	}

	enabled_ = true;
	auto r = std::make_shared<WasapiRender>(this, device_id_);
	if (!r->start()) {
		enabled_ = false;
		return;
	}
	render_ = r;
#else
	enabled_ = true;
#endif
}

bool TrackChain::setDevice(const std::string &deviceId)
{
	const bool was = enabled();
	stop();
	{
		std::lock_guard<std::mutex> lk(mutex_);
		device_id_ = deviceId;
	}
	if (was && !deviceId.empty())
		setEnabled(true);
	return true;
}

/* -------- 轨道音频回调 -------- */

static std::vector<float> g_scratch;
static std::mutex g_scratch_mutex;

void route_audio_callback(void *param, size_t mix_idx, struct audio_data *data)
{
	(void)mix_idx;
	TrackChain *chain = static_cast<TrackChain *>(param);
	if (!chain || !data || !chain->enabled())
		return;
	const size_t frames = data->frames;
	const size_t mi = mix_idx < 6 ? mix_idx : 0;
	if (!frames || !data->data[0]) {
		static uint64_t last_log_empty[6] = {};
		uint64_t now0 = os_gettime_ns();
		if (now0 - last_log_empty[mi] > 3000000000ULL) {
			last_log_empty[mi] = now0;
			blog(LOG_INFO, "[音频路由] 轨道 %d 收到空帧！", (int)mi + 1);
		}
		return;
	}
	std::lock_guard<std::mutex> lk(g_scratch_mutex);
	g_scratch.resize(frames * 2);
	const float *l = reinterpret_cast<const float *>(data->data[0]);
	const float *r = data->data[1] ? reinterpret_cast<const float *>(data->data[1]) : l;
	float peak = 0.f;
	for (size_t i = 0; i < frames; ++i) {
		g_scratch[i * 2 + 0] = l[i];
		g_scratch[i * 2 + 1] = r[i];
		const float a0 = fabsf(l[i]);
		const float a1 = fabsf(r[i]);
		if (a0 > peak) peak = a0;
		if (a1 > peak) peak = a1;
	}
	chain->push(g_scratch.data(), frames);
	{
		static uint64_t last_log[6] = {};
		static float peak_acc[6] = {};
		uint64_t now = os_gettime_ns();
		if (peak > peak_acc[mi]) peak_acc[mi] = peak;
		if (now - last_log[mi] > 15000000000ULL) {
			last_log[mi] = now;
			blog(LOG_INFO, "[音频路由] 轨道 %d 收到 %d 帧，峰值 %.3f",
			     (int)mi + 1, (int)frames, peak_acc[mi]);
			peak_acc[mi] = 0.f;
		}
	}
}

/* -------- AudioRouter -------- */

AudioRouter &AudioRouter::instance()
{
	static AudioRouter inst;
	return inst;
}

void AudioRouter::start()
{
	if (started_)
		return;
	/* 跟随 OBS 的全局音频采样率（48k / 44.1k 都可），不再写死 48k */
	struct obs_audio_info aoi = {};
	obs_get_audio_info(&aoi);
	g_mix_rate = aoi.samples_per_sec > 0 ? (int)aoi.samples_per_sec : 48000;
	blog(LOG_INFO, "[音频路由] OBS 混音采样率：%d Hz", g_mix_rate);

	struct audio_convert_info conv = {};
	conv.format = AUDIO_FORMAT_FLOAT_PLANAR;
	conv.samples_per_sec = (unsigned int)g_mix_rate;
	conv.speakers = SPEAKERS_STEREO;
	for (size_t i = 0; i < 6; ++i)
		obs_add_raw_audio_callback(i, &conv, route_audio_callback, &tracks_[i]);
	started_ = true;
}

void AudioRouter::setPrefillMs(int ms)
{
	if (ms < 10)
		ms = 10;
	if (ms > 80)
		ms = 80;
	if (g_prefill_ms == ms)
		return;
	g_prefill_ms = ms;
	blog(LOG_INFO, "[音频路由] 预填充延时改为 %dms，重启已启用的轨道", ms);

	/* 重建已启用的轨道，让新档位立即生效 */
	for (int i = 0; i < 6; ++i) {
		TrackChain &t = tracks_[i];
		if (!t.enabled())
			continue;
		std::string dev = t.deviceId();
		t.stop();
		t.setDevice(dev);
		t.setEnabled(true);
	}
}

int AudioRouter::prefillMs() const
{
	return g_prefill_ms;
}

void AudioRouter::stop()
{
	if (!started_)
		return;
	for (size_t i = 0; i < 6; ++i) {
		obs_remove_raw_audio_callback(i, route_audio_callback, &tracks_[i]);
		tracks_[i].stop();
	}
	started_ = false;
}

std::vector<AudioDevice> AudioRouter::enumerateDevices()
{
	std::vector<AudioDevice> out;
#if defined(_WIN32)
	IMMDeviceEnumerator *enumr = nullptr;
	HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
				      __uuidof(IMMDeviceEnumerator), (void **)&enumr);
	if (FAILED(hr) || !enumr)
		return out;
	IMMDeviceCollection *coll = nullptr;
	if (SUCCEEDED(enumr->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &coll)) && coll) {
		UINT count = 0;
		coll->GetCount(&count);
		for (UINT i = 0; i < count; ++i) {
			IMMDevice *dev = nullptr;
			if (FAILED(coll->Item(i, &dev)) || !dev)
				continue;
			LPWSTR wid = nullptr;
			if (SUCCEEDED(dev->GetId(&wid)) && wid) {
				std::string name;
				IPropertyStore *store = nullptr;
				if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store) {
					PROPVARIANT v;
					PropVariantInit(&v);
					if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &v)) &&
					    v.vt == VT_LPWSTR)
						name = w2u(v.pwszVal);
					PropVariantClear(&v);
					store->Release();
				}
				std::string id = w2u(wid);
				if (!id.empty())
					out.push_back({id, name.empty() ? id : name});
				CoTaskMemFree(wid);
			}
			dev->Release();
		}
	}
	if (coll)
		coll->Release();
	enumr->Release();
#endif
	return out;
}
//（注：内容由AI生成）
