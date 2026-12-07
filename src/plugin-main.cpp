#include "audio-router.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/bmem.h>
#include <util/platform.h>
#include <util/dstr.h>
#include <util/threading.h>

#include <QWidget>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QComboBox>
#include <QCheckBox>
#include <QPushButton>
#include <QListWidget>
#include <QScrollArea>
#include <QFrame>
#include <QAbstractItemView>
#include <QInputDialog>
#include <QMessageBox>
#include <QSignalBlocker>
#include <QTimer>
#include <QStringList>

#include <atomic>
#include <cmath>
#include <map>
#include <mutex>
#include <string>
#include <vector>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-audio-router", "zh-CN")

#define LOG(fmt, ...) blog(LOG_INFO, "[音频路由] " fmt, ##__VA_ARGS__)

/* ========================= 全局源 + 热键 ========================= */

/* 单个全局源的直采输出：源音频 -> 自己的 TrackChain -> 自选设备 */
struct GlobalOut {
	std::string uuid;
	std::string device;
	std::shared_ptr<TrackChain> chain;
	std::atomic<bool> in_scene{false}; /* 该源在当前场景里：交给混音输出，避免双份 */
};

struct GlobalEntry {
	std::string uuid;
	std::string name;
	std::string device;
	obs_weak_source_t *weak = nullptr;
	bool active = false;
};

static std::vector<GlobalEntry> g_globals;
static std::map<std::string, std::shared_ptr<GlobalOut>> g_outs;
static std::map<std::string, obs_hotkey_id> g_src_hks; /* uuid -> 热键 id */
static std::map<int, std::string> g_hk_uuid;           /* 热键 id -> uuid */
static std::recursive_mutex g_mutex; /* 可重入：内部调用会嵌套加锁 */
static obs_data_t *g_config = nullptr;

static const char *kConfig = "config.json";

static void save_config();
static void out_start(const std::string &uuid);
static void out_stop(const std::string &uuid);
static void refresh_skip_flags();
static void global_enable(const std::string &uuid);
static void global_toggle(const std::string &uuid);
static void global_set_active(const std::string &uuid, bool on);

/* 取配置里该源保存过的热键绑定 */
static obs_data_array_t *saved_binding(const std::string &uuid)
{
	obs_data_array_t *found = nullptr;
	if (!g_config)
		return nullptr;
	obs_data_array_t *arr = obs_data_get_array(g_config, "hk_sources");
	if (!arr)
		return nullptr;
	for (size_t i = 0; i < obs_data_array_count(arr) && !found; ++i) {
		obs_data_t *o = obs_data_array_item(arr, i);
		if (uuid == obs_data_get_string(o, "uuid"))
			found = obs_data_get_array(o, "hotkey");
		obs_data_release(o);
	}
	obs_data_array_release(arr);
	return found;
}

static void on_source_hotkey(void *, obs_hotkey_id hid, obs_hotkey_t *, bool pressed)
{
	if (!pressed)
		return;
	std::string uuid;
	{
		std::lock_guard<std::recursive_mutex> lk(g_mutex);
		auto it = g_hk_uuid.find((int)hid);
		if (it == g_hk_uuid.end())
			return;
		uuid = it->second;
	}
	global_toggle(uuid);
}

/* 给一个音频源注册「打开全局输出」热键，并恢复绑定 */
static void ensure_source_hotkey(const std::string &uuid, const std::string &name)
{
	if (g_src_hks.find(uuid) != g_src_hks.end())
		return;
	std::string hk_name = "audio_router_open_" + uuid;
	std::string desc = "全局音频【" + name + "】开/关";
	obs_hotkey_id id =
		obs_hotkey_register_frontend(hk_name.c_str(), desc.c_str(), on_source_hotkey, nullptr);
	if (id == OBS_INVALID_HOTKEY_ID)
		return;
	g_src_hks[uuid] = id;
	g_hk_uuid[(int)id] = uuid;
	if (obs_data_array_t *b = saved_binding(uuid)) {
		obs_hotkey_load(id, b);
		obs_data_array_release(b);
	}
}

/* 扫描所有音频源，补齐热键（新增的源也能出现热键项） */
static void register_all_source_hotkeys()
{
	obs_enum_sources(
		[](void *, obs_source_t *src) {
			if (!(obs_source_get_output_flags(src) & OBS_SOURCE_AUDIO))
				return true;
			const char *n = obs_source_get_name(src);
			if (!n || !*n)
				return true;
			ensure_source_hotkey(obs_source_get_uuid(src), n);
			return true;
		},
		nullptr);
}

/* ========================= 全局源直采输出 ========================= */

struct FindCtx {
	obs_source_t *target;
	bool found;
};

static bool find_item_cb(obs_scene_t *scene, obs_source_t *source, void *param)
{
	UNUSED_PARAMETER(scene);
	auto *c = static_cast<FindCtx *>(param);
	if (source == c->target) {
		c->found = true;
		return false;
	}
	return true;
}

/* 这个源是否在当前程序场景里（在的话混音已经会输出它，直采要跳过避免双份） */
static bool src_in_current_scene(obs_source_t *src)
{
	obs_source_t *scene_src = obs_frontend_get_current_scene();
	if (!scene_src)
		return false;
	bool found = false;
	obs_scene_t *scene = obs_scene_from_source(scene_src);
	if (scene) {
		FindCtx ctx{src, false};
		obs_scene_enum_items(scene, find_item_cb, &ctx);
		found = ctx.found;
	}
	obs_source_release(scene_src);
	return found;
}

static void refresh_skip_flags()
{
	std::vector<std::shared_ptr<GlobalOut>> outs;
	{
		std::lock_guard<std::recursive_mutex> lk(g_mutex);
		for (auto &kv : g_outs)
			outs.push_back(kv.second);
	}
	for (auto &o : outs) {
		obs_source_t *src = obs_get_source_by_uuid(o->uuid.c_str());
		if (!src)
			continue;
		o->in_scene.store(src_in_current_scene(src));
		obs_source_release(src);
	}
}

/* 源音频回调：直接把源音频写进它自己的输出设备 */
static void global_audio_cb(void *param, obs_source_t *source, const struct audio_data *audio,
			    bool muted)
{
	UNUSED_PARAMETER(source);
	auto *out = static_cast<GlobalOut *>(param);
	if (!out || !out->chain || !out->chain->enabled())
		return;
	if (muted || !audio || !audio->frames || !audio->data[0])
		return;
	if (out->in_scene.load())
		return;

	static thread_local std::vector<float> buf;
	const size_t frames = audio->frames;
	const int spk = audio->speakers > 0 ? audio->speakers : 1;
	buf.resize(frames * 2);
	const float *c0 = reinterpret_cast<const float *>(audio->data[0]);
	const float *c1 = audio->data[1] ? reinterpret_cast<const float *>(audio->data[1])
					 : (spk >= 2 ? nullptr : c0);
	float peak = 0.f;
	for (size_t i = 0; i < frames; ++i) {
		const float l = c0[i];
		const float r = (spk >= 2 && c1) ? c1[i] : l;
		buf[i * 2 + 0] = l;
		buf[i * 2 + 1] = r;
		if (fabsf(l) > peak)
			peak = fabsf(l);
		if (fabsf(r) > peak)
			peak = fabsf(r);
	}
	out->chain->push(buf.data(), frames);

	static thread_local uint64_t last_log = 0;
	static thread_local float peak_acc = 0.f;
	if (peak > peak_acc)
		peak_acc = peak;
	uint64_t now = os_gettime_ns();
	if (now - last_log > 3000000000ULL) {
		last_log = now;
		blog(LOG_INFO, "[音频路由] 全局直采 %s：%d 帧，峰值 %.3f，写入设备",
		     out->uuid.c_str(), (int)frames, peak_acc);
		peak_acc = 0.f;
	}
}

static std::string global_device_of(const std::string &uuid)
{
	std::lock_guard<std::recursive_mutex> lk(g_mutex);
	for (auto &e : g_globals)
		if (e.uuid == uuid)
			return e.device;
	return std::string();
}

static void out_start(const std::string &uuid)
{
	{
		std::lock_guard<std::recursive_mutex> lk(g_mutex);
		if (g_outs.count(uuid))
			return;
	}
	obs_source_t *src = obs_get_source_by_uuid(uuid.c_str());
	if (!src)
		return;

	auto out = std::make_shared<GlobalOut>();
	out->uuid = uuid;
	out->device = global_device_of(uuid);
	out->chain = std::make_shared<TrackChain>();
	out->chain->setDevice(out->device);
	if (!out->device.empty())
		out->chain->setEnabled(true);
	out->in_scene.store(src_in_current_scene(src));
	{
		std::lock_guard<std::recursive_mutex> lk(g_mutex);
		g_outs[uuid] = out;
	}
	obs_source_add_audio_capture_callback(src, global_audio_cb, out.get());
	blog(LOG_INFO, "[音频路由] 全局直采启动：%s -> %s", obs_source_get_name(src),
	     out->device.empty() ? "(未选设备)" : out->device.c_str());
	obs_source_release(src);
}

static void out_stop(const std::string &uuid)
{
	obs_source_t *src = obs_get_source_by_uuid(uuid.c_str());
	std::shared_ptr<GlobalOut> keep;
	{
		std::lock_guard<std::recursive_mutex> lk(g_mutex);
		auto it = g_outs.find(uuid);
		if (it != g_outs.end()) {
			keep = it->second;
			if (src)
				obs_source_remove_audio_capture_callback(src, global_audio_cb,
									 keep.get());
			g_outs.erase(it);
		}
	}
	if (keep) {
		keep->chain->setEnabled(false);
		keep->chain->stop();
	}
	if (src)
		obs_source_release(src);
}

/* 改设备：重建输出链 */
static void global_set_device(const std::string &uuid, const std::string &dev)
{
	bool was_active = false;
	{
		std::lock_guard<std::recursive_mutex> lk(g_mutex);
		for (auto &e : g_globals) {
			if (e.uuid == uuid) {
				e.device = dev;
				was_active = e.active;
				break;
			}
		}
	}
	if (was_active) {
		out_stop(uuid);
		out_start(uuid);
	}
}

/* ========================= 全局源状态 ========================= */

static void set_source_active(const std::string &uuid, bool on)
{
	obs_source_t *src = obs_get_source_by_uuid(uuid.c_str());
	if (!src)
		return;
	if (on) {
		obs_source_inc_active(src);
		out_start(uuid);
		blog(LOG_INFO, "[音频路由] 打开全局源：%s", obs_source_get_name(src));
	} else {
		out_stop(uuid);
		obs_source_dec_active(src);
		blog(LOG_INFO, "[音频路由] 关闭全局源：%s", obs_source_get_name(src));
	}
	obs_source_release(src);
}

/* 看门狗：确保开启中的全局源始终是活跃状态（切场景不再断音） */
static void keep_globals_alive()
{
	std::vector<std::string> actives;
	{
		std::lock_guard<std::recursive_mutex> lk(g_mutex);
		for (auto &e : g_globals)
			if (e.active)
				actives.push_back(e.uuid);
	}
	for (auto &u : actives) {
		obs_source_t *src = obs_get_source_by_uuid(u.c_str());
		if (!src)
			continue;
		if (!obs_source_active(src)) {
			obs_source_inc_active(src);
			blog(LOG_INFO, "[音频路由] 重新激活全局源：%s",
			     obs_source_get_name(src));
		}
		obs_source_release(src);
	}
	refresh_skip_flags();
}

static bool in_global_list(const std::string &uuid)
{
	for (auto &e : g_globals)
		if (e.uuid == uuid)
			return true;
	return false;
}

/* 热键动作：加进列表并直接打开（已在列表则只打开） */
static void global_enable(const std::string &uuid)
{
	obs_source_t *src = obs_get_source_by_uuid(uuid.c_str());
	if (!src)
		return;
	std::string name = obs_source_get_name(src);
	obs_source_release(src);

	{
		std::lock_guard<std::recursive_mutex> lk(g_mutex);
		for (auto &e : g_globals) {
			if (e.uuid == uuid) {
				if (!e.active) {
					e.active = true;
					set_source_active(uuid, true);
					LOG("热键打开全局输出：%s", name.c_str());
				}
				return;
			}
		}
	}

	obs_source_t *src2 = obs_get_source_by_uuid(uuid.c_str());
	if (!src2)
		return;
	GlobalEntry e;
	e.uuid = uuid;
	e.name = name;
	e.weak = obs_source_get_weak_source(src2);
	e.active = true;
	obs_source_release(src2);
	{
		std::lock_guard<std::recursive_mutex> lk(g_mutex);
		g_globals.push_back(e);
	}
	set_source_active(uuid, true);
	LOG("热键加入并打开全局输出：%s", name.c_str());
	save_config();
}

/* 热键动作：开/关切换（不在列表时加入并打开） */
static void global_toggle(const std::string &uuid)
{
	bool is_on = false;
	{
		std::lock_guard<std::recursive_mutex> lk(g_mutex);
		for (auto &e : g_globals) {
			if (e.uuid == uuid) {
				is_on = e.active;
				break;
			}
		}
	}
	if (is_on)
		global_set_active(uuid, false);
	else
		global_enable(uuid);
}

static void global_set_active(const std::string &uuid, bool on)
{
	{
		std::lock_guard<std::recursive_mutex> lk(g_mutex);
		bool found = false;
		for (auto &e : g_globals) {
			if (e.uuid != uuid)
				continue;
			e.active = on;
			set_source_active(uuid, on);
			found = true;
			break;
		}
		if (!found)
			return;
	}
	save_config();
}

static void global_remove(const std::string &uuid)
{
	std::lock_guard<std::recursive_mutex> lk(g_mutex);
	for (size_t i = 0; i < g_globals.size(); ++i) {
		if (g_globals[i].uuid != uuid)
			continue;
		out_stop(uuid);
		if (g_globals[i].active)
			set_source_active(uuid, false);
		if (g_globals[i].weak)
			obs_weak_source_release(g_globals[i].weak);
		g_globals.erase(g_globals.begin() + i);
		break;
	}
	save_config();
}

/* ========================= 配置读写 ========================= */

static void save_config()
{
	if (!g_config)
		return;
	obs_data_clear(g_config);

	obs_data_array_t *tracks = obs_data_array_create();
	for (int i = 0; i < 6; ++i) {
		obs_data_t *t = obs_data_create();
		obs_data_set_string(t, "device", AudioRouter::instance().track(i).deviceId().c_str());
		obs_data_set_bool(t, "enabled", AudioRouter::instance().track(i).enabled());
		obs_data_array_push_back(tracks, t);
		obs_data_release(t);
	}
	obs_data_set_array(g_config, "tracks", tracks);
	obs_data_array_release(tracks);

	obs_data_array_t *gl = obs_data_array_create();
	for (auto &e : g_globals) {
		obs_data_t *o = obs_data_create();
		obs_data_set_string(o, "uuid", e.uuid.c_str());
		obs_data_set_string(o, "device", e.device.c_str());
		obs_data_set_bool(o, "active", e.active);
		obs_data_array_push_back(gl, o);
		obs_data_release(o);
	}
	obs_data_set_array(g_config, "globals", gl);
	obs_data_array_release(gl);

	obs_data_array_t *hks = obs_data_array_create();
	for (auto &kv : g_src_hks) {
		obs_data_t *o = obs_data_create();
		obs_data_set_string(o, "uuid", kv.first.c_str());
		obs_data_array_t *a = obs_hotkey_save(kv.second);
		obs_data_set_array(o, "hotkey", a);
		obs_data_array_release(a);
		obs_data_array_push_back(hks, o);
		obs_data_release(o);
	}
	obs_data_set_array(g_config, "hk_sources", hks);
	obs_data_array_release(hks);

	char *path = obs_module_config_path(kConfig);
	if (!path)
		return;

	struct dstr dir = {0};
	dstr_copy(&dir, path);
	char *slash = strrchr(dir.array, '/');
	if (!slash)
		slash = strrchr(dir.array, '\\');
	if (slash && slash > dir.array) {
		dstr_resize(&dir, (size_t)(slash - dir.array));
		os_mkdirs(dir.array);
	}
	dstr_free(&dir);

	bool ok = obs_data_save_json_safe(g_config, path, "tmp", "bak");
	if (ok)
		blog(LOG_INFO, "[音频路由] 配置已保存：%s", path);
	else
		blog(LOG_WARNING, "[音频路由] 配置保存失败：%s", path);
	bfree(path);
}

static void load_tracks()
{
	obs_data_array_t *arr = obs_data_get_array(g_config, "tracks");
	if (!arr)
		return;
	for (size_t i = 0; i < 6 && i < obs_data_array_count(arr); ++i) {
		obs_data_t *t = obs_data_array_item(arr, i);
		std::string dev = obs_data_get_string(t, "device");
		AudioRouter::instance().track((int)i).setDevice(dev);
		if (obs_data_get_bool(t, "enabled"))
			AudioRouter::instance().track((int)i).setEnabled(true);
		obs_data_release(t);
	}
	obs_data_array_release(arr);
}

static void load_globals()
{
	{
		std::lock_guard<std::recursive_mutex> lk(g_mutex);
		for (auto &e : g_globals)
			if (e.weak)
				obs_weak_source_release(e.weak);
		g_globals.clear();
	}
	obs_data_array_t *arr = obs_data_get_array(g_config, "globals");
	if (!arr)
		return;
	for (size_t i = 0; i < obs_data_array_count(arr); ++i) {
		obs_data_t *o = obs_data_array_item(arr, i);
		std::string uuid = obs_data_get_string(o, "uuid");
		std::string device = obs_data_get_string(o, "device");
		bool active = obs_data_get_bool(o, "active");
		obs_source_t *src = obs_get_source_by_uuid(uuid.c_str());
		if (src) {
			std::string name = obs_source_get_name(src);
			GlobalEntry e;
			e.uuid = uuid;
			e.name = name;
			e.device = device;
			e.weak = obs_source_get_weak_source(src);
			e.active = active;
			obs_source_release(src);
			{
				std::lock_guard<std::recursive_mutex> lk(g_mutex);
				g_globals.push_back(e);
			}
			if (active)
				set_source_active(uuid, true);
		}
		obs_data_release(o);
	}
	obs_data_array_release(arr);
}

/* ========================= 面板 ========================= */

class RouterDock : public QWidget {
public:
	explicit RouterDock(QWidget *parent = nullptr) : QWidget(parent) { build(); }
	void refreshDevices();
	void refreshGlobals();

	QComboBox *combo_[6] = {};
	QCheckBox *enable_[6] = {};
	QListWidget *list_ = nullptr;

private:
	void build();
	void addGlobalByDialog();
};

static RouterDock *g_dock = nullptr;

static const char *kStyle = R"(
QWidget#routerDock { background:#1e1e24; }
QLabel#title { color:#eaeaee; font-size:15px; font-weight:600; }
QLabel#sub { color:#7a7a86; font-size:11px; }
QLabel#sec { color:#9a9aa6; font-size:11px; }
QLabel#track { color:#c9c9d2; font-size:12px; }
QLabel#hint { color:#686873; font-size:11px; }
QComboBox { background:#1b1b21; border:1px solid #33333c; border-radius:6px; padding:4px 8px; color:#d7d7de; min-height:22px; }
QComboBox::drop-down { border:0; width:18px; }
QCheckBox { color:#c9c9d2; spacing:6px; }
QCheckBox::indicator { width:13px; height:13px; border:1px solid #44444f; border-radius:3px; background:#24242b; }
QCheckBox::indicator:checked { background:#43c97b; border-color:#43c97b; }
QCheckBox::indicator:hover { border-color:#5a5a68; }
QListWidget::item { background:transparent; border:0; }
QListWidget::item:selected { background:transparent; }
QPushButton { background:#2c2c35; border:1px solid #373741; border-radius:6px; color:#b9b9c3; padding:5px 12px; }
QPushButton:hover { background:#33333d; }
QListWidget { background:#26262d; border:0; border-radius:7px; padding:4px; }
QPushButton#delBtn { background:#33333c; color:#9a9aa6; border:0; border-radius:5px; padding:0; font-size:14px; }
QPushButton#delBtn:hover { background:#4a3138; color:#ff6b6b; }
)";

void RouterDock::build()
{
	setObjectName("routerDock");
	setStyleSheet(kStyle);
	setMinimumWidth(380);

	auto *outer = new QVBoxLayout(this);
	outer->setContentsMargins(0, 0, 0, 0);
	outer->setSpacing(0);

	auto *scroll = new QScrollArea(this);
	scroll->setWidgetResizable(true);
	scroll->setFrameShape(QFrame::NoFrame);
	scroll->setStyleSheet("QScrollArea{background:#1e1e24;border:0;}");
	scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	auto *content = new QWidget(scroll);
	content->setObjectName("routerDock");
	scroll->setWidget(content);
	outer->addWidget(scroll);

	auto *root = new QVBoxLayout(content);
	root->setContentsMargins(14, 12, 14, 12);
	root->setSpacing(8);

	auto *title = new QLabel("音频路由", content);
	title->setObjectName("title");
	root->addWidget(title);
	auto *sub = new QLabel("轨道输出 · 全局音频源   v1.0.9", content);
	sub->setObjectName("sub");
	root->addWidget(sub);

	auto *s1 = new QLabel("轨道输出", content);
	s1->setObjectName("sec");
	root->addWidget(s1);

	AudioRouter &router = AudioRouter::instance();
	for (int i = 0; i < 6; ++i) {
		auto *row = new QHBoxLayout();
		auto *lab = new QLabel(QString("轨道 %1").arg(i + 1), content);
		lab->setObjectName("track");
		lab->setFixedWidth(48);
		row->addWidget(lab);

		auto *combo = new QComboBox(content);
		combo->addItem("未选择设备", QString());
		row->addWidget(combo, 1);
		combo_[i] = combo;

		auto *chk = new QCheckBox("启用", content);
		chk->setChecked(router.track(i).enabled());
		row->addWidget(chk);
		enable_[i] = chk;
		root->addLayout(row);

		connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
			[this, i](int idx) {
				QString id = combo_[i]->itemData(idx).toString();
				AudioRouter::instance().track(i).setDevice(id.toStdString());
				if (!id.isEmpty()) {
					QSignalBlocker b(enable_[i]);
					enable_[i]->setChecked(true);
					AudioRouter::instance().track(i).setEnabled(true);
				}
				save_config();
			});
		connect(chk, &QCheckBox::toggled, this, [this, i](bool on) {
			QString id = combo_[i]->currentData().toString();
			AudioRouter::instance().track(i).setEnabled(on && !id.isEmpty());
			save_config();
		});
	}

	auto *s2 = new QLabel("全局音频源", content);
	s2->setObjectName("sec");
	root->addWidget(s2);

	list_ = new QListWidget(content);
	list_->setSelectionMode(QAbstractItemView::NoSelection);
	list_->setFocusPolicy(Qt::NoFocus);
	list_->setMinimumHeight(72);
	root->addWidget(list_);

	auto *hint = new QLabel(QString::fromUtf8("全局源自己选输出设备，勾「全局」即直采输出；音量/静音仍由 OBS 混音器控制"), content);
	hint->setObjectName("hint");
	hint->setWordWrap(true);
	root->addWidget(hint);

	auto *bottom = new QHBoxLayout();
	auto *refresh = new QPushButton("刷新设备", content);
	auto *add = new QPushButton("添加源", content);
	bottom->addStretch(1);
	bottom->addWidget(refresh);
	bottom->addWidget(add);
	root->addLayout(bottom);

	connect(refresh, &QPushButton::clicked, this, [this]() {
		refreshDevices();
		if (list_)
			list_->clear();
		refreshGlobals();
	});
	connect(add, &QPushButton::clicked, this, [this]() { addGlobalByDialog(); });

	refreshDevices();
	refreshGlobals();

	/* 热键可能在非 UI 线程触发，定时同步显示 */
	auto *timer = new QTimer(this);
	timer->setInterval(1200);
	connect(timer, &QTimer::timeout, this, [this]() {
		static int tick = 0;
		register_all_source_hotkeys();
		keep_globals_alive();
		refreshGlobals();
		if (++tick >= 30) {
			tick = 0;
			save_config();
		}
	});
	timer->start();
}

void RouterDock::refreshDevices()
{
	auto devs = AudioRouter::instance().enumerateDevices();
	for (int i = 0; i < 6; ++i) {
		if (!combo_[i])
			continue;
		QString keep = combo_[i]->currentData().toString();
		QSignalBlocker block(combo_[i]);
		combo_[i]->clear();
		combo_[i]->addItem("未选择设备", QString());
		for (auto &d : devs)
			combo_[i]->addItem(QString::fromStdString(d.name),
					   QString::fromStdString(d.id));
		int idx = keep.isEmpty() ? 0 : combo_[i]->findData(keep);
		combo_[i]->setCurrentIndex(idx >= 0 ? idx : 0);
		if (enable_[i]) {
			QSignalBlocker b(enable_[i]);
			enable_[i]->setChecked(AudioRouter::instance().track(i).enabled());
		}
	}
}

static void fill_dev_combo(QComboBox *c, const std::string &cur)
{
	QSignalBlocker b(c);
	c->clear();
	c->addItem("未选择设备", QString());
	for (auto &d : AudioRouter::instance().enumerateDevices())
		c->addItem(QString::fromStdString(d.name), QString::fromStdString(d.id));
	QString keep = QString::fromStdString(cur);
	int idx = keep.isEmpty() ? 0 : c->findData(keep);
	c->setCurrentIndex(idx >= 0 ? idx : 0);
}

void RouterDock::refreshGlobals()
{
	if (!list_)
		return;
	std::vector<GlobalEntry> copy;
	{
		std::lock_guard<std::recursive_mutex> lk(g_mutex);
		copy = g_globals;
	}
	if (list_->count() == (int)copy.size()) {
		for (int i = 0; i < list_->count(); ++i) {
			QWidget *w = list_->itemWidget(list_->item(i));
			if (!w)
				continue;
			if (auto *dot = w->findChild<QLabel *>("dot")) {
				dot->setText(copy[i].active ? "●" : "○");
				dot->setStyleSheet(copy[i].active ? "color:#43c97b;"
								  : "color:#4a4a55;");
			}
			if (auto *chk = w->findChild<QCheckBox *>("chk")) {
				QSignalBlocker b(chk);
				chk->setChecked(copy[i].active);
			}
			if (auto *dev = w->findChild<QComboBox *>("dev")) {
				/* 只在设备不一致时重建，避免打断用户正在展开的下拉 */
				if (dev->currentData().toString().toStdString() != copy[i].device)
					fill_dev_combo(dev, copy[i].device);
			}
		}
		return;
	}

	list_->clear();
	for (auto &e : copy) {
		QListWidgetItem *item = new QListWidgetItem(list_);
		QWidget *row = new QWidget(list_);
		auto *h = new QHBoxLayout(row);
		h->setContentsMargins(8, 4, 8, 4);
		auto *dot = new QLabel(e.active ? "●" : "○", row);
		dot->setObjectName("dot");
		dot->setStyleSheet(e.active ? "color:#43c97b;" : "color:#4a4a55;");
		h->addWidget(dot);
		auto *name = new QLabel(QString::fromStdString(e.name), row);
		name->setStyleSheet("color:#dcdce3;font-size:12px;");
		h->addWidget(name, 1);

		auto *dev = new QComboBox(row);
		dev->setObjectName("dev");
		dev->setMinimumWidth(96);
		dev->setMaximumWidth(150);
		fill_dev_combo(dev, e.device);
		h->addWidget(dev);
		connect(dev, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
			[uuid = e.uuid, dev](int idx) {
				std::string id = dev->itemData(idx).toString().toStdString();
				global_set_device(uuid, id);
				save_config();
			});

		auto *chk = new QCheckBox("全局", row);
		chk->setObjectName("chk");
		chk->setChecked(e.active);
		connect(chk, &QCheckBox::toggled, this, [uuid = e.uuid](bool on) {
			global_set_active(uuid, on);
			save_config();
		});
		h->addWidget(chk);
		auto *del = new QPushButton("×", row);
		del->setObjectName("delBtn");
		del->setFixedSize(24, 20);
		connect(del, &QPushButton::clicked, this, [uuid = e.uuid]() {
			global_remove(uuid);
			if (g_dock)
				g_dock->refreshGlobals();
			save_config();
		});
		h->addWidget(del);
		row->setMinimumHeight(34);
		item->setSizeHint(QSize(0, 34));
		list_->setItemWidget(item, row);
	}
}

void RouterDock::addGlobalByDialog()
{
	std::vector<std::pair<QString, QString>> cand;
	obs_enum_sources(
		[](void *param, obs_source_t *src) {
			auto *out = static_cast<std::vector<std::pair<QString, QString>> *>(param);
			const char *n = obs_source_get_name(src);
			if (!n || !*n || !(obs_source_get_output_flags(src) & OBS_SOURCE_AUDIO))
				return true;
			std::string uuid = obs_source_get_uuid(src);
			{
				std::lock_guard<std::recursive_mutex> lk(g_mutex);
				if (in_global_list(uuid))
					return true;
			}
			out->push_back({QString::fromUtf8(n), QString::fromStdString(uuid)});
			return true;
		},
		&cand);

	QStringList names;
	for (auto &c : cand)
		names << c.first;
	if (names.isEmpty()) {
		QMessageBox::information(this, "添加源", "当前没有可添加的音频源");
		return;
	}
	bool ok = false;
	QString sel =
		QInputDialog::getItem(this, "添加源", "选择要全局输出的音频源：", names, 0, false, &ok);
	if (!ok || sel.isEmpty())
		return;
	for (auto &c : cand) {
		if (c.first == sel) {
			std::string uuid = c.second.toStdString();
			global_enable(uuid);
			std::string dev = global_device_of(uuid);
			if (dev.empty()) {
				auto devs = AudioRouter::instance().enumerateDevices();
				if (!devs.empty())
					global_set_device(uuid, devs.front().id);
			}
			break;
		}
	}
	refreshGlobals();
	save_config();
}

/* ========================= 生命周期 ========================= */

static void createDock()
{
	if (g_dock)
		return;
	g_dock = new RouterDock(nullptr);
	obs_frontend_add_dock_by_id("obs_audio_router_dock", "音频路由", g_dock);
}

static void on_frontend(enum obs_frontend_event ev, void *data)
{
	UNUSED_PARAMETER(data);
	switch (ev) {
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
		createDock();
		load_tracks();
		load_globals();
		register_all_source_hotkeys();
		if (g_dock) {
			g_dock->refreshDevices();
			g_dock->refreshGlobals();
		}
		break;
	case OBS_FRONTEND_EVENT_SCENE_CHANGED:
	case OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED:
		refresh_skip_flags();
		break;
	case OBS_FRONTEND_EVENT_SCENE_LIST_CHANGED:
		register_all_source_hotkeys();
		break;
	default:
		break;
	}
}

bool obs_module_load(void)
{
	char *path = obs_module_config_path(kConfig);
	if (path) {
		g_config = obs_data_create_from_json_file(path);
		bfree(path);
	}
	if (!g_config)
		g_config = obs_data_create();

	AudioRouter::instance().start();
	obs_frontend_add_event_callback(on_frontend, nullptr);
	blog(LOG_INFO, "[音频路由] 版本 v1.0.9 已加载");
	return true;
}

void obs_module_unload(void)
{
	obs_frontend_remove_event_callback(on_frontend, nullptr);
	{
		std::vector<std::string> uuids;
		{
			std::lock_guard<std::recursive_mutex> lk(g_mutex);
			for (auto &kv : g_outs)
				uuids.push_back(kv.first);
		}
		for (auto &u : uuids)
			out_stop(u);
	}
	save_config();
	g_dock = nullptr;
	AudioRouter::instance().stop();
	if (g_config) {
		obs_data_release(g_config);
		g_config = nullptr;
	}
}
//（注：内容由AI生成）
