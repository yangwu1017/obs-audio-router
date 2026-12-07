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

	const uint64_t t_start = os_gettime_ns();
	const UINT32 rate = wfx_->nSamplesPerSec ? wfx_->nSamplesPerSec : 48000;
	/* 本轨道在 OBS 里实际拿到的帧率（等于 OBS 的全局音频采样率） */
	const UINT32 mix_rate = (UINT32)(g_mix_rate > 0 ? g_mix_rate : 48000);
	const bool is_float =
		(wfx_->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
		(wfx_->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
		 reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wfx_)->SubFormat ==
			 KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
	const int channels = wfx_->nChannels ? wfx_->nChannels : 2;
	/* 每样本容器字节：按块对齐算，24-in-32 这类格式才不会错位 */
	const int container =
		wfx_->nBlockAlign && channels ? (int)(wfx_->nBlockAlign / channels) : 4;
	int valid_bits = (int)wfx_->wBitsPerSample;
	if (wfx_->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
		const WAVEFORMATEXTENSIBLE *ex =
			reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wfx_);
		if (ex->Samples.wValidBitsPerSample)
			valid_bits = (int)ex->Samples.wValidBitsPerSample;
	}
	if (valid_bits <= 0)
		valid_bits = container * 8;
	const double ratio = (double)mix_rate / (double)rate;
	const bool passthru_hint = (rate == mix_rate);

	std::vector<float> src;
	/* 启动填充阶段不算“险情”，否则刚起来就把水位顶到最高 */
	bool warmed_ = false;
	/* 与运行期一致：水位下限 30ms（设备一块就 22ms，太低会补样本出爆音） */
	const int lvl_ms = std::max(g_prefill_ms + g_auto_extra_ms, 30);
	const size_t prefill = (size_t)((double)mix_rate * lvl_ms / 1000.0);
	{
		int guard = 0;
		while (!stop_flag_.load() && owner_->available() < prefill && guard++ < 300)
			Sleep(10);
	}

	/* 固定延时 = 预填充 + 设备缓冲 + 一个混音块（OBS 1024 帧） */
	{
		const int dev_ms = rate ? (int)(buffer_frames_ * 1000 / rate) : 0;
		const int blk_ms = mix_rate ? (int)(1024 * 1000 / mix_rate) : 21;
		blog(LOG_INFO,
		     "[音频路由] 轨道固定延时 ≈ %dms（预填充 %d + 设备缓冲 %d + 混音块 %d）%s",
		     lvl_ms + dev_ms + blk_ms, lvl_ms, dev_ms, blk_ms,
		     passthru_hint ? "直通" : "重采样");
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

		/* 设备率与 OBS 混音率一致就完全直通（48k/44.1k/96k 都一样，比特级无损） */
		const bool passthru = (rate == mix_rate);
		const size_t need_src = passthru
						? (size_t)avail
						: (size_t)std::ceil((avail + 2) * ratio) + 4;

		/* pull() 取的是交织立体声，每帧 2 个 float，按 2 倍分配 */
		src.resize((need_src + 2) * 2);

		const uint64_t now_pre = os_gettime_ns();
		/* 水位控制分两级：
		   1) 精细：超目标 20ms 就每块多丢 1 帧（0.1%），抵消时钟漂移
		   2) 粗调：涨过目标+120ms 说明精细补偿追不上，一次性回落到目标，
		      否则延迟会一路涨到几百毫秒（实测涨到过 300ms） */
		/* 每轮都重新读档位+自适应增量，否则运行中调整不会生效 */
		/* 设备块本身就有 22ms（1056 帧），水位低于一块时下一次取数很可能不够，
		   got<avail 就会用末样本/静音补齐 —— 那就是听得到的爆音。
		   所以给一个下限：水位不低于 30ms，用户的档位只在 30ms 之上生效 */
		const int cur_lvl_ms =
			std::max(g_prefill_ms + g_auto_extra_ms, 30);
		const size_t target = (size_t)((double)mix_rate * cur_lvl_ms / 1000.0);
		const size_t hi = target + (size_t)(mix_rate / 50);
		const size_t cap = target + (size_t)(mix_rate / 8); /* +125ms */

		size_t level = owner_->available();
		if (level > cap) {
			const size_t excess = level - target;
			/* 每次最多丢 10ms，分几轮收回去；一次性抽掉上百毫秒会听成"咔" */
			const size_t step_max = (size_t)(mix_rate / 100);
			const size_t drop_now =
				excess > step_max ? step_max : excess;
			owner_->dropOld(drop_now);
			over_drop += drop_now;
			fade_in_ = 64;
			static thread_local int warn_win = 0;
			if (++warn_win % 4 == 1)
				blog(LOG_INFO,
				     "[音频路由] 水位 %dms 过高，分次回落到 %dms（本次丢 %d 帧）",
				     (int)(level * 1000 / mix_rate), cur_lvl_ms,
				     (int)drop_now);
			level = owner_->available();
		}

		/* 缓冲几乎见底（<8ms）记一次险情，用来触发自动抬高水位；
		   这种“差一点就空”的情况原来的欠载计数抓不到，表现就是断音/爆音 */
		if (!warmed_ && now_pre - t_start > 3000000000ULL)
			warmed_ = true;
		if (warmed_ && level < (size_t)(mix_rate / 125))
			++under_frames;

		/* 反向补偿：水位明显低于目标就少取一段、用末样本补上，
		   避免缓冲一路见底（见底就是断音/爆音） */
		size_t want = need_src;
		UINT32 backfill = 0;
		if (level > hi) {
			want = need_src + 1;
			++over_drop;
		} else if (level + (size_t)(mix_rate / 200) < target && need_src > 64) {
			backfill = (UINT32)std::min<size_t>(64, need_src - 1);
			want = need_src - backfill;
		}
		/* 丢帧/补帧都会在块边界造成波形硬切，听感就是"咔/滋滋"。
		   发生补偿时用 16 个样本线性交叉淡化，把接缝抹平 */
		const UINT32 xfade = ((level > hi || backfill > 0) && have_last_) ? 64 : 0;
		const size_t got = owner_->pull(src.data(), want);
		/* 只有连“计划要取的量”都拿不到，才算真的欠载（补帧区不算）；
		   启动填充阶段同样不计 */
		if (got < want && warmed_)
			under_frames += (want - got);

		size_t used = 0;

		auto write_frame = [&](UINT32 i, float l, float r) {
			BYTE *frame = buf + (size_t)i * (size_t)wfx_->nBlockAlign;
			for (int c = 0; c < channels; ++c) {
				float v = (c == 0) ? l : (c == 1 ? r : 0.f);
				/* 软限幅：超幅不硬切，避免高频破音；同时记录真实电平 */
				const float a = fabsf(v);
				if (a > peak_out_)
					peak_out_ = a;
				if (a > 1.f) {
					++clip_frames_;
					const float over = a - 1.f;
					const float soft = 1.f - 1.f / (1.f + over * 2.f);
					v = v > 0.f ? soft : -soft;
				}
				BYTE *dst = frame + (size_t)c * (size_t)container;
				if (is_float && container == 4) {
					*(float *)dst = v;
				} else if (container == 2) {
					*(int16_t *)dst = (int16_t)(v * 32767.f);
				} else if (container == 3) {
					int32_t sv = (int32_t)(v * 8388607.f);
					dst[0] = (BYTE)(sv & 0xFF);
					dst[1] = (BYTE)((sv >> 8) & 0xFF);
					dst[2] = (BYTE)((sv >> 16) & 0xFF);
				} else if (container == 4) {
					/* 整型 32 位容器：按有效位缩放后左对齐（24-in-32 必须这样写） */
					const float scale = (float)(1u << (valid_bits - 1));
					int32_t sv = (int32_t)(v * scale);
					const int shift = 32 - valid_bits;
					if (shift > 0 && shift < 32)
						sv = (int32_t)((uint32_t)sv << shift);
					*(int32_t *)dst = sv;
				}
			}
		};

		if (passthru) {
			/* 48k 设备：完全不经重采样，比特级直通 */
			for (UINT32 i = 0; i < avail; ++i) {
				if (i >= got && i < got + backfill && have_last_) {
					/* 补帧区：重复末样本，保持连续，不制造静音空档 */
					write_frame(i, last_l_, last_r_);
					continue;
				}
				if (i < got) {
					/* 轻微渐入，缓解丢帧后的硬切 */
					float l = src[i * 2 + 0];
					float r = src[i * 2 + 1];
					if (i < xfade) {
						const float t = (float)(i + 1) / (float)xfade;
						l = last_l_ + (l - last_l_) * t;
						r = last_r_ + (r - last_r_) * t;
					}
					if (fade_in_ > 0) {
						const float g = 1.f - (float)fade_in_ / 64.f;
						l *= g;
						r *= g;
						--fade_in_;
					}
					last_l_ = l;
					last_r_ = r;
					have_last_ = true;
					write_frame(i, l, r);
				} else {
					/* 欠载：写静音，绝不重复末样本（那是嗡嗡声的来源） */
					write_frame(i, 0.f, 0.f);
				}
			}
		} else {
			/* 其他采样率（44.1k/96k/192k…）：三次 Hermite 插值，优于线性 */
			for (UINT32 i = 0; i < avail; ++i) {
				if (used >= got) {
					write_frame(i, 0.f, 0.f);
					continue;
				}
				while (pos_ >= 1.0) {
					pos_ -= 1.0;
					prev2_l_ = last_l_;
					prev2_r_ = last_r_;
					if (used < got) {
						last_l_ = src[used * 2 + 0];
						last_r_ = src[used * 2 + 1];
						have_last_ = true;
						++used;
					}
				}
				float l = last_l_, r = last_r_;
				if (have_last_ && used + 1 < got) {
					const float n1l = src[used * 2 + 0];
					const float n1r = src[used * 2 + 1];
					const float n2l = src[(used + 1) * 2 + 0];
					const float n2r = src[(used + 1) * 2 + 1];
					const double t = pos_;
					auto h = [](float a, float b, float c, float d, double tt) {
						const double t2 = tt * tt, t3 = t2 * tt;
						return (float)(0.5 * ((2.f * b) +
								      (-a + c) * tt +
								      (2.f * a - 5.f * b + 4.f * c - d) * t2 +
								      (-a + 3.f * b - 3.f * c + d) * t3));
					};
					l = h(prev2_l_, last_l_, n1l, n2l, t);
					r = h(prev2_r_, last_r_, n1r, n2r, t);
				}
				pos_ += ratio;
				write_frame(i, l, r);
			}
		}
		render_->ReleaseBuffer(avail, 0);

		uint64_t now = os_gettime_ns();
		if (now - last_stat_ > 3000000000ULL) {
			last_stat_ = now;
			const bool anomaly = under_frames > 0 || clip_frames_ > 0;
			static thread_local int quiet_win = 0;
			/* 正常时每 12 秒打一行，有险情立刻打，避免刷屏 */
			if (anomaly || ++quiet_win >= 4) {
				quiet_win = 0;
				blog(LOG_INFO,
				     "[音频路由] 设备侧：缓冲 %.0fms 欠载 %d 帧 丢帧 %d 峰值 %.2f 削波 %d 帧",
				     (double)owner_->available() * 1000.0 / (double)mix_rate,
				     (int)under_frames, (int)over_drop, (double)peak_out_,
				     (int)clip_frames_);
			}
			if (under_frames > 0) {
				clean_win_ = 0;
				if (g_auto_extra_ms < 40) {
					g_auto_extra_ms += 10;
					blog(LOG_INFO,
					     "[音频路由] 负载偏高（本窗口险情 %d 次），水位自动提到 %dms（实际延时≈%dms）",
					     (int)under_frames, g_prefill_ms + g_auto_extra_ms,
					     g_prefill_ms + g_auto_extra_ms +
						     (int)(buffer_frames_ * 1000 / rate) + 21);
				}
			} else if (++clean_win_ >= 10) {
				clean_win_ = 0;
				if (g_auto_extra_ms > 0) {
					g_auto_extra_ms -= 10;
					blog(LOG_INFO,
					     "[音频路由] 负载恢复稳定，水位回落到 %dms（实际延时≈%dms）",
					     g_prefill_ms + g_auto_extra_ms,
					     g_prefill_ms + g_auto_extra_ms +
						     (int)(buffer_frames_ * 1000 / rate) + 21);
				}
			}
			under_frames = 0;
			over_drop = 0;
			peak_out_ = 0.f;
			clip_frames_ = 0;
		}
	}

		closeDevice();
		ready_ = false;
		if (stop_flag_.load())
			break;
		/* 运行中出错（设备被拔/独占/格式变化）：稍等后重新打开 */
		for (int i = 0; i < 10 && !stop_flag_.load(); ++i)
			Sleep(100);
	}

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
