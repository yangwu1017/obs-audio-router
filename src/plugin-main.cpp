#include "audio-router.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <media-io/audio-io.h>
#include <util/vec2.h>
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

struct GlobalEntry {
	std::string uuid;
	std::string name;
	obs_weak_source_t *weak = nullptr;
	bool active = false;
};

static std::vector<GlobalEntry> g_globals;
static std::map<std::string, obs_hotkey_id> g_src_hks; /* uuid -> 热键 id */
static std::map<int, std::string> g_hk_uuid;           /* 热键 id -> uuid */
static std::recursive_mutex g_mutex; /* 可重入：内部调用会嵌套加锁 */
static obs_data_t *g_config = nullptr;

static const char *kConfig = "config.json";

static void save_config();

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

/* ============ 全局源：把源注入所有场景，走原生混音进轨道 ============ */

static const char *kInjectOwner = "audio_router_owner";

struct CollectCtx {
	const std::string *uuid;
	std::vector<obs_sceneitem_t *> items;
};

static bool collect_inject_cb(obs_scene_t *scene, obs_sceneitem_t *item, void *param)
{
	UNUSED_PARAMETER(scene);
	auto *c = static_cast<CollectCtx *>(param);
	if (!item)
		return true;
	obs_data_t *ps = obs_sceneitem_get_private_settings(item);
	const char *owner = obs_data_get_string(ps, kInjectOwner);
	if (owner && *c->uuid == owner) {
		obs_sceneitem_addref(item);
		c->items.push_back(item);
	}
	obs_data_release(ps);
	return true;
}

/* 把源放进每个还没有它的场景（注入副本不可见、置底、带归属标记） */
static int inject_into_all_scenes(const std::string &uuid)
{
	obs_source_t *src = obs_get_source_by_uuid(uuid.c_str());
	if (!src)
		return 0;
	const char *name = obs_source_get_name(src);
	obs_frontend_source_list scenes = {};
	obs_frontend_get_scenes(&scenes);
	int added = 0;
	for (size_t i = 0; i < scenes.sources.num; ++i) {
		obs_scene_t *sc = obs_scene_from_source(scenes.sources.array[i]);
		if (!sc)
			continue;
		if (obs_scene_find_source(sc, name))
			continue; /* 这个场景里已经有它了 */
		obs_sceneitem_t *item = obs_scene_add(sc, src);
		if (!item)
			continue;
		obs_data_t *ps = obs_sceneitem_get_private_settings(item);
		obs_data_set_string(ps, kInjectOwner, uuid.c_str());
		obs_data_release(ps);
		obs_sceneitem_set_visible(item, true);
		obs_sceneitem_set_order(item, OBS_ORDER_MOVE_BOTTOM);
		/* 缩到 0 保证画面上看不见，音频照常进混音 */
		vec2 zero = {0.0f, 0.0f};
		obs_sceneitem_set_scale(item, &zero);
		obs_sceneitem_release(item);
		++added;
	}
	obs_frontend_source_list_free(&scenes);
	obs_source_release(src);
	return added;
}

static int remove_from_all_scenes(const std::string &uuid)
{
	CollectCtx ctx{&uuid, {}};
	obs_frontend_source_list scenes = {};
	obs_frontend_get_scenes(&scenes);
	for (size_t i = 0; i < scenes.sources.num; ++i) {
		obs_scene_t *sc = obs_scene_from_source(scenes.sources.array[i]);
		if (sc)
			obs_scene_enum_items(sc, collect_inject_cb, &ctx);
	}
	obs_frontend_source_list_free(&scenes);
	for (auto *item : ctx.items)
		obs_sceneitem_remove(item); /* 会释放我们持有的引用 */
	return (int)ctx.items.size();
}

/* 兜底：某些场景的注入项被 OBS 清掉（新建场景、场景重载）就补回来 */
static void ensure_injections()
{
	std::vector<std::string> actives;
	{
		std::lock_guard<std::recursive_mutex> lk(g_mutex);
		for (auto &e : g_globals)
			if (e.active)
				actives.push_back(e.uuid);
	}
	for (auto &u : actives)
		inject_into_all_scenes(u);
}

/* ========================= 全局源状态 ========================= */

static void set_source_active(const std::string &uuid, bool on)
{
	obs_source_t *src = obs_get_source_by_uuid(uuid.c_str());
	if (!src)
		return;
	if (on) {
		obs_source_inc_active(src);
		const int n = inject_into_all_scenes(uuid);
		blog(LOG_INFO, "[音频路由] 全局源启用：%s，注入 %d 个场景",
		     obs_source_get_name(src), n);
	} else {
		const int n = remove_from_all_scenes(uuid);
		obs_source_dec_active(src);
		blog(LOG_INFO, "[音频路由] 全局源关闭：%s，清理 %d 个场景注入",
		     obs_source_get_name(src), n);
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
	ensure_injections();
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
	blog(LOG_INFO, "[音频路由] 开始载入轨道配置");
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
	int loaded = 0;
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
		bool active = obs_data_get_bool(o, "active");
		obs_source_t *src = obs_get_source_by_uuid(uuid.c_str());
		if (src) {
			std::string name = obs_source_get_name(src);
			GlobalEntry e;
			e.uuid = uuid;
			e.name = name;
			e.weak = obs_source_get_weak_source(src);
			e.active = active;
			obs_source_release(src);
			{
				std::lock_guard<std::recursive_mutex> lk(g_mutex);
				g_globals.push_back(e);
			}
			++loaded;
			blog(LOG_INFO, "[音频路由] 载入全局源：%s active=%d", name.c_str(),
			     (int)active);
			if (active)
				set_source_active(uuid, true);
		}
		obs_data_release(o);
	}
	obs_data_array_release(arr);
	blog(LOG_INFO, "[音频路由] 全局源共载入 %d 个", loaded);
}

/* ========================= 面板 ========================= */

class RouterDock : public QWidget {
public:
	explicit RouterDock(QWidget *parent = nullptr) : QWidget(parent) { build(); }
	void refreshDevices();
	void refreshGlobals();
	void ensureWide();

	QComboBox *combo_[6] = {};
	QCheckBox *enable_[6] = {};
	QListWidget *list_ = nullptr;

private:
	void build();
	void addGlobalByDialog();
};

static RouterDock *g_dock = nullptr;

/* 面板被 OBS 记住成很窄时，强制撑到能完整显示内容 */
void RouterDock::ensureWide()
{
	const int need = 400;
	if (width() < need)
		resize(need, qMax(height(), 560));
	if (auto *p = parentWidget()) {
		if (p->width() < need)
			p->resize(need, qMax(p->height(), 560));
	}
}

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
	setMinimumSize(400, 560);

	auto *outer = new QVBoxLayout(this);
	outer->setContentsMargins(0, 0, 0, 0);
	outer->setSpacing(0);

	auto *scroll = new QScrollArea(this);
	scroll->setWidgetResizable(true);
	scroll->setFrameShape(QFrame::NoFrame);
	scroll->setStyleSheet("QScrollArea{background:#1e1e24;border:0;}");
	scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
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
	auto *sub = new QLabel("轨道输出 · 全局音频源   v1.4.0", content);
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
		lab->setFixedWidth(42);
		row->addWidget(lab);

		auto *combo = new QComboBox(content);
		combo->addItem("未选择设备", QString());
		/* 设备名很长时允许缩窄，避免把整行撑宽导致右侧被裁 */
		combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
		combo->setMinimumContentsLength(8);
		combo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
		combo->setMinimumWidth(70);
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

	auto *hint = new QLabel(QString::fromUtf8("全局源按其混音器勾选的轨道注入输出，切场景不断音；音量/静音仍由 OBS 混音器控制"), content);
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
		/* 以输出链里真实的设备为准，否则重启后会显示成“未选择设备” */
		QString keep = QString::fromStdString(
			AudioRouter::instance().track(i).deviceId());
		if (keep.isEmpty())
			keep = combo_[i]->currentData().toString();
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
			global_enable(c.second.toStdString());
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
			QTimer::singleShot(0, g_dock, [d = g_dock]() { d->ensureWide(); });
			QTimer::singleShot(400, g_dock, [d = g_dock]() { d->ensureWide(); });
		}
		break;
	case OBS_FRONTEND_EVENT_SCENE_CHANGED:
	case OBS_FRONTEND_EVENT_TRANSITION_STOPPED:
		/* 切场景后立刻刷新（in_scene 判定 + 保活） */
		keep_globals_alive();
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
	blog(LOG_INFO, "[音频路由] 版本 v1.4.0 已加载");
	return true;
}

void obs_module_unload(void)
{
	obs_frontend_remove_event_callback(on_frontend, nullptr);
	for (auto &e : g_globals)
		if (e.active)
			remove_from_all_scenes(e.uuid);
	save_config();
	g_dock = nullptr;
	AudioRouter::instance().stop();
	if (g_config) {
		obs_data_release(g_config);
		g_config = nullptr;
	}
}
//（注：内容由AI生成）
