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
#include <QDockWidget>
#include <QScreen>
#include <QWindow>
#include <QMainWindow>
#include <QSignalBlocker>

#include <cstring>
#include <string>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-audio-router", "zh-CN")

#define LOG(fmt, ...) blog(LOG_INFO, "[音频路由] " fmt, ##__VA_ARGS__)

/* ========================= 配置 ========================= */

static obs_data_t *g_config = nullptr;
static const char *kConfig = "config.json";
/* 是否已经做过"首次摆位"，存进配置，避免每次启动都重新居中 */
static bool g_panel_init = false;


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
	obs_data_set_bool(g_config, "panel_init", g_panel_init);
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
	QCheckBox *lat_row_[3] = {};

private:
	void build();
};

static RouterDock *g_dock = nullptr;

void RouterDock::ensureWide()
{
	/* 宽度要够放“轨道N + 设备名 + 启用”，高度按内容的实际需求给足，
	   这样六条轨道一打开就全部显示，不用手动拉大 */
	const int need_w = 400;
	int need_h = 300;
	if (auto *lay = layout()) {
		const QSize hint = lay->sizeHint();
		need_h = qMax(need_h, hint.height());
	}

	if (width() < need_w)
		resize(need_w, qMax(height(), need_h));
	else if (height() < need_h)
		resize(width(), need_h);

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
QComboBox { background:#1b1b21; border:1px solid #33333c; border-radius:6px; padding:3px 8px; color:#d7d7de; min-height:20px; }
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
	setMinimumSize(400, 300);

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

	/* 延时档位：三个互斥勾选，压成一行，越小延迟越低、越容易欠载 */
	{
		auto *row = new QHBoxLayout();
		row->setSpacing(10);
		auto *lab = new QLabel("延时", content);
		lab->setObjectName("track");
		lab->setFixedWidth(42);
		row->addWidget(lab);

		int cur = AudioRouter::instance().prefillMs();
		auto *c10 = new QCheckBox("低 10ms", content);
		auto *c20 = new QCheckBox("中 20ms", content);
		auto *c40 = new QCheckBox("高 40ms", content);
		for (auto *c : {c10, c20, c40}) {
			c->setAutoExclusive(true);
			row->addWidget(c);
		}
		c10->setChecked(cur == 10);
		c20->setChecked(cur == 20);
		c40->setChecked(cur == 40);
		row->addStretch(1);
		root->addLayout(row);

		for (auto *c : {c10, c20, c40}) {
			connect(c, &QCheckBox::clicked, this, [this, c]() {
				int ms = 20;
				if (c->text().contains("10"))
					ms = 10;
				else if (c->text().contains("40"))
					ms = 40;
				AudioRouter::instance().setPrefillMs(ms);
				save_config();
			});
		}
		lat_row_[0] = c10;
		lat_row_[1] = c20;
		lat_row_[2] = c40;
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
			/* 状态没变化就不写盘，避免频繁写文件 */
			std::string sig;
			sig = std::to_string(AudioRouter::instance().prefillMs());
			for (int i = 0; i < 6; ++i) {
				sig += "|";
				sig += AudioRouter::instance().track(i).deviceId();
				sig += AudioRouter::instance().track(i).enabled() ? "1" : "0";
			}
			static std::string last_sig;
			if (sig != last_sig) {
				last_sig = sig;
				save_config();
			}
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

static bool createDock()
{
	if (g_dock)
		return true;
	/* 主窗口还没建好就注册，OBS 会把面板挂成一个没有父窗的怪东西（拖不动、卡住），
	   所以必须先确认主窗口存在 */
	if (!obs_frontend_get_main_window())
		return false;
	g_dock = new RouterDock(nullptr);
	obs_frontend_add_dock_by_id("obs_audio_router_dock", "音频路由", g_dock);

	/* 面板的开/关、悬浮位置、尺寸全部交给 OBS 自己记（user.ini 的 DockState），
	   插件不参与显示逻辑，避免出现浮动小窗、强制停靠之类的副作用 */

	/* 只有第一次安装（配置里没有 panel_init 标记）才把它摆到屏幕中间，
	   之后一律交给 OBS 记住的位置，插件不再干预 */
	if (!g_panel_init) {
		g_panel_init = true;
		QTimer::singleShot(400, []() {
			if (!g_dock)
				return;
			QWidget *pw = g_dock->parentWidget();
			QDockWidget *dw = qobject_cast<QDockWidget *>(pw);
			if (!dw)
				return;
			if (!dw->isVisible())
				return;
			dw->setFloating(true);
			QRect g = (dw->windowHandle() && dw->windowHandle()->screen())
					  ? dw->windowHandle()->screen()->availableGeometry()
					  : QRect(0, 0, 1920, 1080);
			dw->move(g.center() - QPoint(dw->width() / 2, dw->height() / 2));
			/* 轻微改一次尺寸，让 Qt 重新走一遍浮动窗的布局；
			   否则第一次会压在 OBS 上且拖不动（手动拖一次尺寸就正常） */
			dw->resize(dw->width(), dw->height() + 1);
			dw->resize(dw->width(), dw->height() - 1);
		});
	}
	return true;
}

static void on_frontend(enum obs_frontend_event ev, void *data)
{
	UNUSED_PARAMETER(data);
	switch (ev) {
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
		/* 兜底：万一模块加载阶段注册失败，这里补一次 */
		if (!g_dock)
			createDock();
		load_tracks();
		if (g_dock) {
			int ms = AudioRouter::instance().prefillMs();
			for (auto *c : g_dock->lat_row_) {
				if (!c)
					continue;
				QSignalBlocker b(c);
				c->setChecked(ms == 10 ? c == g_dock->lat_row_[0]
						       : ms == 40 ? c == g_dock->lat_row_[2]
								  : c == g_dock->lat_row_[1]);
			}
		}
		if (g_dock) {
			g_dock->refreshDevices();
			for (int ms : {0, 200, 500, 900})
				QTimer::singleShot(ms, g_dock,
						   [d = g_dock]() { d->ensureWide(); });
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
	g_panel_init = obs_data_has_user_value(g_config, "panel_init");

	/* 尽早注册（主窗口已存在时），这样 OBS 才会把面板纳入自己的停靠布局记录；
	   主窗口还没建好则留给 FINISHED_LOADING 兜底 */
	createDock();

	AudioRouter::instance().start();
	obs_frontend_add_event_callback(on_frontend, nullptr);
	blog(LOG_INFO, "[音频路由] 版本 " AR_VERSION " 已加载");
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
