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
	float last_l_ = 0.f, last_r_ = 0.f;
	bool have_last_ = false;
};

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

	event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!event_)
		return false;

	hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
				 AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST,
				 200000, 0, wfx_, nullptr);
	if (FAILED(hr))
		return false;
	if (FAILED(client_->SetEventHandle(event_)))
		return false;
	if (FAILED(client_->GetBufferSize(&buffer_frames_)))
		return false;
	if (FAILED(client_->GetService(__uuidof(IAudioRenderClient), (void **)&render_)) || !render_)
		return false;
	if (FAILED(client_->Start()))
		return false;

	pos_ = 0.0;
	have_last_ = false;
	return true;
}

void WasapiRender::threadMain()
{
	running_ = true;
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	if (!openDevice()) {
		failed_ = true;
		closeDevice();
		CoUninitialize();
		return;
	}
	ready_ = true;

	const UINT32 rate = wfx_->nSamplesPerSec ? wfx_->nSamplesPerSec : 48000;
	const bool is_float =
		(wfx_->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
		(wfx_->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
		 reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wfx_)->SubFormat ==
			 KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
	const int channels = wfx_->nChannels ? wfx_->nChannels : 2;
	const double ratio = 48000.0 / (double)rate;

	std::vector<float> src;
	const size_t prefill = (size_t)(rate / 16); /* 约 60ms 预填充 */
	{
		int guard = 0;
		while (!stop_flag_.load() && owner_->available() < prefill && guard++ < 300)
			Sleep(10);
	}

	while (!stop_flag_.load()) {
		if (WaitForSingleObject(event_, 20) != WAIT_OBJECT_0)
			continue;
		UINT32 padding = 0;
		if (FAILED(client_->GetCurrentPadding(&padding)))
			break;
		if (padding >= buffer_frames_)
			continue;
		const UINT32 avail = buffer_frames_ - padding;
		BYTE *buf = nullptr;
		if (FAILED(render_->GetBuffer(avail, &buf)) || !buf)
			break;

		const size_t need_src = (size_t)std::ceil(avail * ratio) + 2;
		/* pull() 取的是交织立体声，每帧 2 个 float，必须按 2 倍分配 */
		src.resize(need_src * 2);
		/* 积压太多（时钟漂移）就丢掉一段，避免越积越多变成回声 */
		if (owner_->available() > (size_t)(rate / 2))
			owner_->dropOld(owner_->available() - (size_t)(rate / 8));
		const size_t got = owner_->pull(src.data(), need_src);

		size_t used = 0;
		for (UINT32 i = 0; i < avail; ++i) {
			while (pos_ >= 1.0) {
				pos_ -= 1.0;
				if (used < got) {
					last_l_ = src[used * 2 + 0];
					last_r_ = src[used * 2 + 1];
					have_last_ = true;
					++used;
				}
			}
			float l = have_last_ ? last_l_ : 0.f;
			float r = have_last_ ? last_r_ : 0.f;
			pos_ += ratio;

			if (is_float) {
				float *o = reinterpret_cast<float *>(buf) + (size_t)i * channels;
				o[0] = l;
				for (int c = 1; c < channels; ++c)
					o[c] = (c == 1) ? r : 0.f;
			} else {
				short *o = reinterpret_cast<short *>(buf) + (size_t)i * channels;
				o[0] = (short)std::clamp((int)(l * 32767.f), -32768, 32767);
				for (int c = 1; c < channels; ++c)
					o[c] = (c == 1)
						       ? (short)std::clamp((int)(r * 32767.f),
									   -32768, 32767)
						       : 0;
			}
		}
		render_->ReleaseBuffer(avail, 0);
	}

	closeDevice();
	running_ = false;
	CoUninitialize();
}
#endif /* _WIN32 */

static constexpr size_t kRingFrames = 48000 * 3; /* 3 秒缓冲 */

void TrackChain::push(const float *interleaved, size_t frames)
{
	std::lock_guard<std::mutex> lk(mutex_);
	if (ring_.empty())
		ring_.assign(kRingFrames * 2, 0.f);
	for (size_t i = 0; i < frames; ++i) {
		ring_[write_pos_ * 2 + 0] = interleaved[i * 2 + 0];
		ring_[write_pos_ * 2 + 1] = interleaved[i * 2 + 1];
		write_pos_ = (write_pos_ + 1) % kRingFrames;
		if (filled_ < kRingFrames)
			++filled_;
		else
			read_pos_ = (read_pos_ + 1) % kRingFrames;
	}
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
	if (!frames || !data->data[0])
		return;
	if (chain->enabled()) {
		static uint64_t last_log[6] = {};
		uint64_t now = os_gettime_ns();
		const size_t mi = mix_idx < 6 ? mix_idx : 0;
		if (now - last_log[mi] > 3000000000ULL) {
			last_log[mi] = now;
			blog(LOG_INFO, "[音频路由] 轨道 %d 收到 %d 帧", (int)mi + 1,
			     (int)frames);
		}
	}
	std::lock_guard<std::mutex> lk(g_scratch_mutex);
	g_scratch.resize(frames * 2);
	const float *l = reinterpret_cast<const float *>(data->data[0]);
	const float *r = data->data[1] ? reinterpret_cast<const float *>(data->data[1]) : l;
	for (size_t i = 0; i < frames; ++i) {
		g_scratch[i * 2 + 0] = l[i];
		g_scratch[i * 2 + 1] = r[i];
	}
	chain->push(g_scratch.data(), frames);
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
	struct audio_convert_info conv = {};
	conv.format = AUDIO_FORMAT_FLOAT_PLANAR;
	conv.samples_per_sec = 48000;
	conv.speakers = SPEAKERS_STEREO;
	for (size_t i = 0; i < 6; ++i)
		obs_add_raw_audio_callback(i, &conv, route_audio_callback, &tracks_[i]);
	started_ = true;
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
