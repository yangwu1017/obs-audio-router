#include "audio-router.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/bmem.h>
#include <util/platform.h>
#include <util/dstr.h>

#include <QWidget>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QComboBox>
#include <QCheckBox>
#include <QPushButton>
#include <QShowEvent>
#include <QScrollArea>
#include <QFrame>
#include <QTimer>
#include <QSignalBlocker>

#include <cstring>
#include <string>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-audio-router", "zh-CN")

#define LOG(fmt, ...) blog(LOG_INFO, "[音频路由] " fmt, ##__VA_ARGS__)

/* ========================= 配置 ========================= */

static obs_data_t *g_config = nullptr;
static const char *kConfig = "config.json";

static void save_config()
{
	if (!g_config)
		return;
	obs_data_clear(g_config);

	obs_data_array_t *tracks = obs_data_array_create();
	for (int i = 0; i < 6; ++i) {
		obs_data_t *t = obs_data_create();
		obs_data_set_string(t, "device",
				    AudioRouter::instance().track(i).deviceId().c_str());
		obs_data_set_bool(t, "enabled", AudioRouter::instance().track(i).enabled());
		obs_data_array_push_back(tracks, t);
		obs_data_release(t);
	}
	obs_data_set_array(g_config, "tracks", tracks);
	obs_data_set_int(g_config, "prefill", AudioRouter::instance().prefillMs());
	obs_data_array_release(tracks);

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
	{
		int pf = (int)obs_data_get_int(g_config, "prefill");
		if (pf >= 10 && pf <= 80)
			AudioRouter::instance().setPrefillMs(pf);
	}

	obs_data_array_t *arr = obs_data_get_array(g_config, "tracks");
	if (!arr)
		return;
	for (size_t i = 0; i < 6 && i < obs_data_array_count(arr); ++i) {
		obs_data_t *t = obs_data_array_item(arr, i);
		std::string dev = obs_data_get_string(t, "device");
		bool en = obs_data_get_bool(t, "enabled");
		AudioRouter::instance().track((int)i).setDevice(dev);
		if (en && !dev.empty())
			AudioRouter::instance().track((int)i).setEnabled(true);
		blog(LOG_INFO, "[音频路由] 轨道 %d：设备=%s 启用=%d", (int)i + 1,
		     dev.empty() ? "(未选择)" : dev.c_str(), (int)en);
		obs_data_release(t);
	}
	obs_data_array_release(arr);
}

/* ========================= 面板 ========================= */

class RouterDock : public QWidget {
public:
	explicit RouterDock(QWidget *parent = nullptr) : QWidget(parent) { build(); }
	void refreshDevices();
	void ensureWide();

protected:
	void showEvent(QShowEvent *e) override
	{
		QWidget::showEvent(e);
		/* 每次显示面板时重新枚举一次，插拔设备无需重启 OBS */
		if (combo_[0])
			refreshDevices();
		ensureWide();
	}


	QComboBox *combo_[6] = {};
	QCheckBox *enable_[6] = {};
	QComboBox *lat_combo_ = nullptr;

private:
	void build();
};

static RouterDock *g_dock = nullptr;

void RouterDock::ensureWide()
{
	const int need_w = 420;
	const int need_h = 360;
	if (width() < need_w || height() < need_h)
		resize(qMax(width(), need_w), qMax(height(), need_h));
	if (auto *p = parentWidget()) {
		if (p->width() < need_w || p->height() < need_h)
			p->resize(qMax(p->width(), need_w), qMax(p->height(), need_h));
	}
}

static const char *kStyle = R"(
QWidget#routerDock { background:#1e1e24; }
QLabel#title { color:#eaeaee; font-size:15px; font-weight:600; }
QLabel#sub { color:#7a7a86; font-size:11px; }
QLabel#sec { color:#9a9aa6; font-size:11px; }
QLabel#track { color:#c9c9d2; font-size:12px; }
QComboBox { background:#1b1b21; border:1px solid #33333c; border-radius:6px; padding:4px 8px; color:#d7d7de; min-height:22px; }
QComboBox::drop-down { border:0; width:18px; }
QCheckBox { color:#c9c9d2; spacing:6px; }
QCheckBox::indicator { width:13px; height:13px; border:1px solid #44444f; border-radius:3px; background:#24242b; }
QCheckBox::indicator:checked { background:#43c97b; border-color:#43c97b; }
QCheckBox::indicator:hover { border-color:#5a5a68; }
)";

void RouterDock::build()
{
	setObjectName("routerDock");
	setStyleSheet(kStyle);
	setMinimumSize(420, 330);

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
	root->setContentsMargins(12, 10, 12, 10);
	root->setSpacing(7);

	auto *title = new QLabel("音频路由", content);
	title->setObjectName("title");
	root->addWidget(title);

	auto *sub = new QLabel("轨道输出 · 跟随 OBS 采样率自适应   v1.5.2", content);
	sub->setObjectName("sub");
	root->addWidget(sub);

	/* 延时档位：预填充越小延迟越低，越容易欠载 */
	{
		auto *row = new QHBoxLayout();
		auto *lab = new QLabel("延时", content);
		lab->setObjectName("track");
		lab->setFixedWidth(42);
		row->addWidget(lab);

		auto *lat = new QComboBox(content);
		lat->addItem("低（10ms）", 10);
		lat->addItem("中（20ms，推荐）", 20);
		lat->addItem("高（40ms，最稳）", 40);
		lat->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
		lat->setMinimumContentsLength(8);
		lat->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
		lat->setMinimumWidth(70);
		int cur = lat->findData(AudioRouter::instance().prefillMs());
		lat->setCurrentIndex(cur >= 0 ? cur : 1);
		row->addWidget(lat, 1);
		root->addLayout(row);

		connect(lat, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
			[this, lat](int idx) {
				int ms = lat->itemData(idx).toInt();
				AudioRouter::instance().setPrefillMs(ms);
				save_config();
			});
		lat_combo_ = lat;
	}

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
				QSignalBlocker b(enable_[i]);
				enable_[i]->setChecked(!id.isEmpty());
				AudioRouter::instance().track(i).setEnabled(!id.isEmpty());
				save_config();
			});
		connect(chk, &QCheckBox::toggled, this, [this, i](bool on) {
			QString id = combo_[i]->currentData().toString();
			AudioRouter::instance().track(i).setEnabled(on && !id.isEmpty());
			save_config();
		});
	}

	root->addStretch(1);

	refreshDevices();

	/* 定时把链里的真实状态同步到界面 */
	auto *timer = new QTimer(this);
	timer->setInterval(1200);
	connect(timer, &QTimer::timeout, this, [this]() {
		static int tick = 0;
		for (int i = 0; i < 6; ++i) {
			if (!enable_[i])
				continue;
			QSignalBlocker b(enable_[i]);
			enable_[i]->setChecked(AudioRouter::instance().track(i).enabled());
		}
		if (++tick >= 40) {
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
		QString keep =
			QString::fromStdString(AudioRouter::instance().track(i).deviceId());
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
		if (g_dock && g_dock->lat_combo_) {
			QSignalBlocker b(g_dock->lat_combo_);
			int idx = g_dock->lat_combo_->findData(
				AudioRouter::instance().prefillMs());
			if (idx >= 0)
				g_dock->lat_combo_->setCurrentIndex(idx);
		}
		if (g_dock) {
			g_dock->refreshDevices();
			QTimer::singleShot(0, g_dock, [d = g_dock]() { d->ensureWide(); });
			QTimer::singleShot(400, g_dock, [d = g_dock]() { d->ensureWide(); });
		}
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
	blog(LOG_INFO, "[音频路由] 版本 v1.5.2 已加载");
	return true;
}

void obs_module_unload(void)
{
	obs_frontend_remove_event_callback(on_frontend, nullptr);
	save_config();
	AudioRouter::instance().stop();
	if (g_config) {
		obs_data_release(g_config);
		g_config = nullptr;
	}
}
//（注：内容由AI生成）
