/*
 * This file is part of the DSView project.
 * DSView is based on PulseView.
 *
 * Copyright (C) 2012 Joel Holdsworth <joel@airwebreathe.org.uk>
 * Copyright (C) 2013 DreamSourceLab <support@dreamsourcelab.com>
 * Copyright (C) 2026 Schildkroet
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301 USA
 */

#include <assert.h>
#include <limits.h>
#include <cmath>

#include <QApplication>
#include <QEvent>
#include <QMouseEvent>
#include <QProxyStyle>
#include <QScrollBar>
#include <QFontMetrics>
#include <QMenu>
#include <algorithm>

#include "groupsignal.h"
#include "decodetrace.h"
#include "header.h"
#include "devmode.h"
#include "ruler.h"
#include "timebar.h"
#include "signal.h"
#include "dsosignal.h"
#include "view.h"
#include "viewport.h"
#include "spectrumtrace.h"
#include "lissajoustrace.h"
#include "analogsignal.h"

#include "../sigsession.h"
#include "../data/logicsnapshot.h"
#include "../dialogs/calibration.h"
#include "../dialogs/lissajousoptions.h"
#include "../dsvdef.h"
#include "../log.h"
#include "../config/appconfig.h"
#include "../appcontrol.h"
#include "../ui/langresource.h"
#include "../ui/contrast.h"
#include "../ui/msgbox.h"


using namespace std;

namespace {

// Overlay scroll bars, as macOS shows them with a trackpad, fade out when
// idle, and Qt then hides them. The view reserves room for its scroll bars
// beside the time pane, so each fade resized the pane: the hover measurement
// went away and the bars came back, over and over. The thin overlay knob
// also left most of that room empty.
// This style keeps them classic: always shown, with a track filling the
// room. The macOS style asks the scroll bar's own style about transience,
// so setting this on just the two bars is enough.
class SolidScrollBarStyle : public QProxyStyle
{
public:
    explicit SolidScrollBarStyle(const QString &key) : QProxyStyle(key) {}

    int styleHint(StyleHint hint, const QStyleOption *option = nullptr,
                  const QWidget *widget = nullptr,
                  QStyleHintReturn *returnData = nullptr) const override
    {
        if (hint == SH_ScrollBar_Transient)
            return 0;
        return QProxyStyle::styleHint(hint, option, widget, returnData);
    }

    int pixelMetric(PixelMetric metric, const QStyleOption *option = nullptr,
                    const QWidget *widget = nullptr) const override
    {
        if (metric == PM_ScrollView_ScrollBarOverlap)
            return 0;
        return QProxyStyle::pixelMetric(metric, option, widget);
    }
};

} // namespace

namespace pv {
namespace view {

const int View::LabelMarginWidth = 70;
const int View::RulerHeight = 50;

const int View::MaxScrollValue = INT_MAX / 2;
const int View::HeightUnit = 20; // also serves as minimum signal height

const int View::SignalMargin = 12;
const int View::SignalMarginCompact = 3;
const int View::SignalSnapGridSize = 10;

int View::get_signal_margin()
{
    return AppConfig::Instance().appOptions.logicChannelDivider
        ? SignalMargin : SignalMarginCompact;
}

const QColor View::CursorAreaColour(220, 231, 243);
const QSizeF View::LabelPadding(4, 4);
const QString View::Unknown_Str = "########";

const QColor View::Red = QColor(213, 15, 37, 255);
const QColor View::Orange = QColor(238, 178, 17, 255);
const QColor View::Blue = QColor(17, 133, 209,  255);
const QColor View::Green = QColor(0, 153, 37, 255);
const QColor View::Purple = QColor(109, 50, 156, 255);
const QColor View::TransparentLightBlue = QColor(17, 133, 209, 200);
const QColor View::TransparentLightRed = QColor(213, 15, 37, 200);
const QColor View::TransparentLightYellow = QColor(255, 233, 115, 200);

QColor View::TriggerColour()
{
    return ui::legible_on(Red, AppConfig::Instance().GetCanvasColor());
}


View::View(SigSession *session, pv::toolbars::SamplingBar *sampling_bar, QWidget *parent) :
    QScrollArea(parent),
    _sampling_bar(sampling_bar),
    _scale(10),
    _preScale(1e-6),
    _maxscale(1e9),
    _minscale(1e-15),
	_x_offset(0),
    _y_offset(0),
    _preOffset(0),
	_updating_scroll(false),
    _solid_bar_style(NULL),
    _trig_hoff(0),
	_show_cursors(false),
    _search_hit(false),
    _show_xcursors(false),
    _hover_point(-1, -1),
    _dso_auto(true),
    _show_lissajous(false),
    _back_ready(false)
{
   _trig_cursor = NULL;
   _search_cursor = NULL;
   _timebar = NULL;
   _cali = NULL;

   _session = session;
   _device_agent = session->get_device();

   _trace_height_factor = AppConfig::Instance().appOptions.traceHeightFactor;
   if (_trace_height_factor < MinTraceHeightFactor || _trace_height_factor > MaxTraceHeightFactor)
       _trace_height_factor = 1.0;

   _dso_split_channels = AppConfig::Instance().appOptions.dsoSplitChannels;

    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
    setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    keep_scroll_bars_shown();
//    setWidgetResizable(true);
//    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    // trace viewport map
    _trace_view_map[SR_CHANNEL_LOGIC] = TIME_VIEW;
    _trace_view_map[SR_CHANNEL_GROUP] = TIME_VIEW;
    _trace_view_map[SR_CHANNEL_DECODER] = TIME_VIEW;
    _trace_view_map[SR_CHANNEL_ANALOG] = TIME_VIEW;
    _trace_view_map[SR_CHANNEL_DSO] = TIME_VIEW;
    _trace_view_map[SR_CHANNEL_FFT] = FFT_VIEW;
    _trace_view_map[SR_CHANNEL_LISSAJOUS] = TIME_VIEW;
    _trace_view_map[SR_CHANNEL_MATH] = TIME_VIEW;

    _active_viewport = NULL;
    _ruler = new Ruler(*this);
    _timebar = new TimeBar(*this);
    _header = new Header(*this);
    _devmode = new DevMode(this, session);

    headerWidth();

    // windows splitter
    _time_viewport = new Viewport(*this, TIME_VIEW);
    _time_viewport->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    _time_viewport->setMinimumHeight(100);

    _fft_viewport = new Viewport(*this, FFT_VIEW);
    _fft_viewport->setVisible(false);
    _fft_viewport->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    _fft_viewport->setMinimumHeight(100);

    _vsplitter = new QSplitter(this);
    _vsplitter->setOrientation(Qt::Vertical);
    _vsplitter->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);

    _viewport_list.push_back(_time_viewport);
    _vsplitter->addWidget(_time_viewport);
    _vsplitter->setCollapsible(0, false);
    _vsplitter->setStretchFactor(0, 2);
    _viewport_list.push_back(_fft_viewport);
    _vsplitter->addWidget(_fft_viewport);
    _vsplitter->setCollapsible(1, false);
    _vsplitter->setStretchFactor(1, 1);

    _viewcenter = new QWidget(this);
    _viewcenter->setContentsMargins(0,0,0,0);
    QGridLayout* layout = new QGridLayout(_viewcenter);
    layout->setSpacing(0);
    layout->setContentsMargins(0,0,0,0);
    _viewcenter->setLayout(layout);
    layout->addWidget(_vsplitter, 0, 0);
    _viewbottom = new ViewStatus(_session, *this);
    _viewbottom->setFixedHeight(StatusHeight);

#ifdef Q_OS_DARWIN
    QWidget *lineSpan = new QWidget(this);
    lineSpan->setFixedHeight(10);
    layout->addWidget(lineSpan, 2, 0);
#endif

    setViewport(_viewcenter);
    headerWidth();
    update_margins();

    _time_viewport->installEventFilter(this);
    _fft_viewport->installEventFilter(this);
	_ruler->installEventFilter(this);
	_header->installEventFilter(this);
    _devmode->installEventFilter(this);

    //tr
    _viewcenter->setObjectName("ViewArea_center");
    _ruler->setObjectName("ViewArea_ruler");
    _timebar->setObjectName("ViewArea_timebar");
    _header->setObjectName("ViewArea_header");

    QColor fore(QWidget::palette().color(QWidget::foregroundRole()));
    fore.setAlpha(View::BackAlpha);

    _show_trig_cursor = false;
    _trig_cursor = new Cursor(*this, -1, 0);
    _trig_cursor->set_colour(View::TransparentLightRed);
    _show_search_cursor = false;
    _search_pos = 0;
    _search_cursor = new Cursor(*this, -1, _search_pos);
    _search_cursor->set_colour(fore);

	connect(horizontalScrollBar(), SIGNAL(valueChanged(int)), this, SLOT(h_scroll_value_changed(int)));
	connect(verticalScrollBar(), SIGNAL(valueChanged(int)), this, SLOT(v_scroll_value_changed(int)));
    connect(verticalScrollBar(), SIGNAL(sliderReleased()), this, SLOT(on_v_scroll_released()));

    // Small wheel/touchpad steps arrive in bursts with no reliable end event
    // (X11 and Windows report no scroll phases), so snap once they pause.
    _v_snap_timer.setSingleShot(true);
    _v_snap_timer.setInterval(VSnapIdleMs);
    connect(&_v_snap_timer, &QTimer::timeout, this, [this]() { snap_v_scroll(); });

    connect(_time_viewport, SIGNAL(measure_updated()),this, SLOT(on_measure_updated()));
    connect(_time_viewport, SIGNAL(prgRate(int)), this, SIGNAL(prgRate(int)));
    connect(_fft_viewport, SIGNAL(measure_updated()), this, SLOT(on_measure_updated()));

    connect(_vsplitter, SIGNAL(splitterMoved(int,int)), this, SLOT(splitterMoved(int, int)));

    connect(_header, SIGNAL(traces_moved()),this, SLOT(on_traces_moved()));
    connect(_header, SIGNAL(header_updated()),this, SLOT(header_updated()));

    // The time bar marks the cursors.
    connect(this, SIGNAL(cursor_update()), _timebar, SLOT(update()));
    connect(this, SIGNAL(cursor_moving()), _timebar, SLOT(update()));
    connect(this, SIGNAL(cursor_moved()), _timebar, SLOT(update()));

    ADD_UI(this);
}

View::~View()
{
    DESTROY_OBJECT(_trig_cursor);
    DESTROY_OBJECT(_search_cursor);
    REMOVE_UI(this);
}

void View::show_wait_trigger()
{
    _time_viewport->show_wait_trigger();
}

void View::set_device()
{
    _devmode->set_device();
}

void View::capture_init()
{
    int width = get_view_width();
    if (width == 0){
        return;
    }

    int mode = _device_agent->get_work_mode();

    if (mode == DSO)
        show_trig_cursor(true);
    else if (!_session->is_repeating())
        show_trig_cursor(false);

    _maxscale = _session->cur_sampletime() / (width * MaxViewRate);

    if (mode == ANALOG){
        set_scale_offset(_maxscale, 0);
    }

    status_clear();

    _trig_hoff = 0;
}

void View::zoom(double steps)
{
    int width = get_view_width();
    if (width > 0)
    {
        zoom(steps, width / 2);
    }
}

void View::set_update(Viewport *viewport, bool need_update)
{
    viewport->set_need_update(need_update);
}

void View::set_all_update(bool need_update)
{
   _time_viewport->set_need_update(need_update);
   _fft_viewport->set_need_update(need_update);
}

double View::get_hori_res()
{
    return _sampling_bar->get_hori_res();
}

void View::update_hori_res()
{
    if (_device_agent->get_work_mode() == DSO) {
        _sampling_bar->hori_knob(0);
    }
}

bool View::zoom(double steps, int offset)
{
    int width = get_view_width();
    if (width == 0){
        return false;
    }

    bool ret = true;
    _preScale = _scale;
    _preOffset = _x_offset;

    if (_device_agent->get_work_mode() != DSO) {
        _scale *= std::pow(3.0/2.0, -steps);
        _scale = max(min(_scale, _maxscale), _minscale);
    }
    else {
        if (_session->is_running_status() && _session->is_instant()){
            return ret;
        }

        // The horizontal knob only moves in whole positions, so sub-step wheel
        // events (high-resolution wheels) have to be summed up first, otherwise
        // they would each be discarded and zooming would never happen.
        const int knob_steps = _dso_zoom_accum.take(steps);

        double hori_res = -1;
        for (int i = 0; i < ABS_VAL(knob_steps); i++)
            hori_res = _sampling_bar->hori_knob(knob_steps > 0 ? -1 : 1);

        if (hori_res > 0) {
            const double scale = _session->cur_view_time() / width;
            _scale = max(min(scale, _maxscale), _minscale);
        }
        else {
            ret = false;
        }
    }

    _x_offset = floor((_x_offset + offset) * (_preScale / _scale) - offset);
    _x_offset = max (min(_x_offset, get_max_offset()), get_min_offset());

    if (_scale != _preScale || _x_offset != _preOffset) {
        _header->update();
        _ruler->update();
        viewport_update();
        update_scroll();
    }

    return ret;
}

void View::vzoom(double steps)
{
    if (_device_agent->have_instance() == false)
        return;

    // Vertical scaling only makes sense for the logic trace window.
    if (_device_agent->get_work_mode() != LOGIC)
        return;

    // Halve the step size (relative to horizontal zoom) for finer adjustment.
    double factor = _trace_height_factor * std::pow(3.0/2.0, steps * 0.5);
    set_trace_height_factor(factor);
}

void View::set_trace_height_factor(double factor)
{
    factor = max(min(factor, MaxTraceHeightFactor), MinTraceHeightFactor);

    if (factor == _trace_height_factor)
        return;

    _trace_height_factor = factor;

    AppConfig &app = AppConfig::Instance();
    app.appOptions.traceHeightFactor = factor;
    app.SaveApp();

    signals_changed(NULL);
    _header->update();
    viewport_update();
    update_scroll();
}

double View::get_trace_font_scale()
{
    // Vertical scaling only applies to the logic trace window (see vzoom()).
    if (_device_agent->have_instance() && _device_agent->get_work_mode() == LOGIC)
        return _trace_height_factor;
    return 1.0;
}

void View::timebase_changed()
{
    int width = get_view_width();
    if (width == 0){
        return;
    }

    if (_device_agent->get_work_mode() != DSO){
        return;
    }

    double scale = this->scale();
    double hori_res = _sampling_bar->get_hori_res();

    if (hori_res > 0){
        scale = _session->cur_view_time() / width;
    }

    set_scale_offset(scale, this->x_offset());
}

void View::set_scale_offset(double scale, int64_t offset)
{
    _preScale = _scale;
    _preOffset = _x_offset;

    _scale = max(min(scale, _maxscale), _minscale);
    _x_offset = floor(max(min(offset, get_max_offset()), get_min_offset()));

    if (_scale != _preScale || _x_offset != _preOffset) {
        update_scroll();
        _header->update();
        _ruler->update();
        viewport_update();
    }
}

void View::set_preScale_preOffset()
{
    set_scale_offset(_preScale, _preOffset);
}

void View::get_traces(int type, std::vector<Trace*> &traces)
{
    assert(_session);

    auto &sigs = _session->get_signals();

    const auto &decode_sigs = _session->get_decode_signals();

    const auto &spectrums = _session->get_spectrum_traces();

    for(auto t : sigs) {
        if (type == ALL_VIEW || _trace_view_map[t->get_type()] == type)
            traces.push_back(t);
    }

    for(auto t : decode_sigs) {
        if (type == ALL_VIEW || _trace_view_map[t->get_type()] == type)
            traces.push_back(t);
    }

    for(auto t : spectrums) {
        if (type == ALL_VIEW || _trace_view_map[t->get_type()] == type)
            traces.push_back(t);
    }

    auto lissajous = _session->get_lissajous_trace();
    if (lissajous && lissajous->enabled() &&
        (type == ALL_VIEW || _trace_view_map[lissajous->get_type()] == type)){
        traces.push_back(lissajous);
    }

    auto math = _session->get_math_trace();
    if (math && math->enabled() &&
        (type == ALL_VIEW || _trace_view_map[math->get_type()] == type)){
        traces.push_back(math);
    }

    sort(traces.begin(), traces.end(), compare_trace_v_offsets);
}

bool View::compare_trace_v_offsets(const Trace *a, const Trace *b)
{
    assert(a);
    assert(b);

    Trace *a1 = const_cast<Trace*>(a);
    Trace *b1 = const_cast<Trace*>(b);
    int v1 = 0;
    int v2 = 0;

    if (a1->get_type() != b1->get_type()){
        v1 = a1->get_type();
        v2 = b1->get_type();
    }
    else if (a1->get_type() == SR_CHANNEL_DSO || a1->get_type() == SR_CHANNEL_ANALOG){
        v1 = a1->get_index();
        v2 = b1->get_index();
    }
    else{
        v1 = a1->get_v_offset();
        v2 = b1->get_v_offset();
    }
    return v1 < v2;
}

bool View::compare_trace_view_index(const Trace *a, const Trace *b)
{
    assert(a);
    assert(b);

    Trace *a1 = const_cast<Trace*>(a);
    Trace *b1 = const_cast<Trace*>(b);
    return a1->get_view_index() < b1->get_view_index();
}

bool View::compare_trace_y(const Trace *a, const Trace *b)
{
    assert(a);
    assert(b);

    Trace *a1 = const_cast<Trace*>(a);
    Trace *b1 = const_cast<Trace*>(b);
    return a1->get_v_offset() < b1->get_v_offset();
}

void View::show_cursors(bool show)
{
	_show_cursors = show;
	_ruler->update();
    viewport_update();
}

void View::show_trig_cursor(bool show)
{
    _show_trig_cursor = show;
    _ruler->update();
    viewport_update();
    marker_cursors_changed();
}

void View::show_search_cursor(bool show)
{
    _show_search_cursor = show;
    _ruler->update();
    viewport_update();
    marker_cursors_changed();
}

void View::status_clear()
{
    _time_viewport->clear_dso_xm();
    _time_viewport->clear_measure();
    _viewbottom->clear();
}

void View::repeat_unshow()
{
    _viewbottom->repeat_unshow();
}

void View::frame_began()
{
    _search_hit = false;
    _search_pos = 0;
    set_search_pos(_search_pos, _search_hit);
}

void View::receive_end()
{
    if (_device_agent->get_work_mode() == LOGIC) {
        bool rle = false;
        uint64_t actual_samples;
        bool ret;

        ret = _device_agent->get_config_bool(SR_CONF_RLE, rle);

        if (ret && rle) {
            ret = _device_agent->get_config_uint64(SR_CONF_ACTUAL_SAMPLES, actual_samples);
            if (ret) {
                if (actual_samples != _session->cur_samplelimits()) {
                    _viewbottom->set_rle_depth(actual_samples);
                }
            }
        }
    }
    _time_viewport->unshow_wait_trigger();
}


void View::receive_trigger(quint64 trig_pos1)
{
    (void)trig_pos1;
    uint64_t trig_pos = _session->get_trigger_pos();
    set_trig_cursor_posistion(trig_pos);
}

void View::set_trig_cursor_posistion(uint64_t trig_pos)
{
    const double time = trig_pos * 1.0 / _session->cur_snap_samplerate();
    _trig_cursor->set_index(trig_pos);

    int width = get_view_width();
    assert(width > 0);

    if (ds_trigger_get_en() ||
        _device_agent->is_virtual() ||
        _device_agent->get_work_mode() == DSO) {
        _show_trig_cursor = true;

        AppConfig &app = AppConfig::Instance();
        if (app.appOptions.trigPosDisplayInMid){
            set_scale_offset(_scale,  (time / _scale) - (width / 2));
        }
    }

    _ruler->update();
    viewport_update();
    marker_cursors_changed();
}

void View::set_trig_pos(int percent)
{
    uint64_t index = _session->cur_samplelimits() * percent / 100;

    if (_session->have_view_data() == false
        || _session->is_working()){
        set_trig_cursor_posistion(index);
    }
}

void View::set_search_pos(uint64_t search_pos, bool hit)
{
    QColor fore(QWidget::palette().color(QWidget::foregroundRole()));
    fore.setAlpha(View::BackAlpha);

    const double time = search_pos * 1.0 / _session->cur_snap_samplerate();
    _search_pos = search_pos;
    _search_hit = hit;
    _search_cursor->set_index(search_pos);
    _search_cursor->set_colour(hit ? View::Blue : fore);

    int width = get_view_width();
    assert(width);

    if (hit) {
        set_scale_offset(_scale,  (time / _scale) - (width / 2));
        _ruler->update();
        viewport_update();
    }

    marker_cursors_changed();
}

void View::normalize_layout()
{
    int v_min = INT_MAX;
    std::vector<Trace*> traces;
    get_traces(ALL_VIEW, traces);
    Trace* top = nullptr;

    if(traces.size() == 0)
        return;

    for(auto t : traces){
        if(t->get_v_offset() < v_min) {
            top = t;
            v_min = t->get_v_offset();
        }
    }

	const int delta = -min(v_min - (top->get_totalHeight() / 2 + 2 * get_signal_margin()), 0);

    verticalScrollBar()->setSliderPosition(delta);
	v_scroll_value_changed(verticalScrollBar()->sliderPosition());
}

void View::get_scroll_layout(int64_t &length, int64_t &offset)
{
    length = ceil(_session->cur_snap_sampletime() / _scale);
    offset = _x_offset;
}

void View::update_scroll()
{
    assert(_viewcenter);

    int width = get_view_width();
    if (width == 0) {
        return;
    }

    const QSize areaSize = QSize(width, get_view_height());

	// Set the horizontal scroll bar
    int64_t length = 0;
    int64_t offset = 0;
	get_scroll_layout(length, offset);
    length = max(length - areaSize.width(), (int64_t)0);

	horizontalScrollBar()->setPageStep(areaSize.width() / 2);

	_updating_scroll = true;

	if (length < MaxScrollValue) {
		horizontalScrollBar()->setRange(0, length);
		horizontalScrollBar()->setSliderPosition(offset);
	} else {
		horizontalScrollBar()->setRange(0, MaxScrollValue);
		horizontalScrollBar()->setSliderPosition(
            _x_offset * 1.0  / length * MaxScrollValue);
	}

    // Set up vertical scrollbar. Only the time-view traces occupy the
    // scrollable top pane; the FFT traces live in the fixed, splitter-sized
    // _fft_viewport. Counting the FFT pane here would invent a scroll range
    // that has no matching time content, so scrolling it would slide the
    // whole left panel out of alignment with the FFT view.
    std::vector<Trace*> traces;
    get_traces(TIME_VIEW, traces);

    // Calculate total required height for the time-pane traces
    int total_height = 0;
    for (auto t : traces) {
        if (t->enabled())
            total_height += t->get_totalHeight() + 2 * get_signal_margin();
    }

    // Rows start below a leading margin (see signals_changed), so count it
    // too, or the last trace can never be scrolled fully into view.
    if (_device_agent->get_work_mode() == LOGIC)
        total_height += get_signal_margin();

    // Scroll the time pane against its own visible height (which excludes the
    // status strip and, when shown, the FFT pane).
    const int avail_height = _time_viewport->height();

    // Enable vertical scrolling if total height exceeds viewport
    if (total_height > avail_height) {
        verticalScrollBar()->setRange(0, total_height - avail_height);
        verticalScrollBar()->setPageStep(avail_height);
    } else {
        verticalScrollBar()->setRange(0, 0);
    }
    _updating_scroll = false;
}

void View::on_v_scroll_released()
{
    snap_v_scroll();
}

bool View::v_snap_enabled()
{
    return _device_agent->have_instance()
        && _device_agent->get_work_mode() == LOGIC
        && AppConfig::Instance().appOptions.logicSnapVScroll;
}

void View::snap_v_scroll()
{
    _v_snap_timer.stop();

    if (v_snap_enabled() == false)
        return;

    const int value = verticalScrollBar()->value();
    const int snapped = snap_v_offset(value);

    if (snapped != value)
        verticalScrollBar()->setValue(snapped);
}

void View::scroll_v_by_wheel(int delta)
{
    QScrollBar *bar = verticalScrollBar();
    const int from = bar->value();
    const int target = min(max(from - delta, bar->minimum()), bar->maximum());

    if (v_snap_enabled() == false) {
        bar->setValue(target);
        return;
    }

    // A mouse wheel detent usually covers several channels; snapping each
    // one keeps every channel on screen whole. Steps smaller than a channel
    // (touchpads, high resolution wheels) would jump a whole channel each if
    // snapped one by one, so they scroll freely and snap when they stop.
    const int pitch = (int)_signalHeight + 2 * get_signal_margin();

    if (qAbs(delta) >= pitch) {
        _v_snap_timer.stop();
        bar->setValue(snap_v_offset(target, from));
    }
    else {
        bar->setValue(target);
        _v_snap_timer.start();
    }
}

void View::update_scale_offset()
{
    int width = get_view_width();
    if (width == 0){
        return;
    }

    if (_device_agent->get_work_mode() != DSO) {
        _maxscale = _session->cur_sampletime() / (width * MaxViewRate);
        _minscale = (1.0 / _session->cur_snap_samplerate()) / MaxPixelsPerSample;
    }
    else {
        _scale = _session->cur_view_time() / width;
        _maxscale = 1e9;
        _minscale = 1e-15;
    }

    _scale = max(min(_scale, _maxscale), _minscale);
    _x_offset = max(min(_x_offset, get_max_offset()), get_min_offset());

    _preScale = _scale;
    _preOffset = _x_offset;

    _ruler->update();
    viewport_update();
}

void View::mode_changed()
{
    if (_device_agent->is_virtual())
        _scale = WellSamplesPerPixel * 1.0 / _session->cur_snap_samplerate();
    _scale = max(min(_scale, _maxscale), _minscale);
}

void View::signals_changed(const Trace* eventTrace)
{
    double actualMargin = get_signal_margin();
    int total_rows = 0;
    int label_size = 0;
    uint8_t max_height = HeightUnit;
    std::vector<Trace*> time_traces;
    std::vector<Trace*> fft_traces;
    std::vector<Trace*> traces;
    std::vector<Trace*> logic_traces;
    std::vector<Trace*> decoder_traces;

    (void)eventTrace;

    // The relayout below places every trace as if the time pane were not
    // scrolled. Remember where it was scrolled to, so that it can be put back
    // afterwards instead of jumping to the top on every resize.
    const QScrollBar *vbar = verticalScrollBar();
    const int old_v_scroll = vbar->value();
    const int old_v_content = vbar->maximum() + vbar->pageStep();

    get_traces(ALL_VIEW, traces);

    for(auto t : traces) {
        if (_trace_view_map[t->get_type()] == TIME_VIEW){
            time_traces.push_back(t);
        }
        else if (_trace_view_map[t->get_type()] == FFT_VIEW){
            if (t->enabled())
                fft_traces.push_back(t);
        }

        if (t->get_type() == SR_CHANNEL_LOGIC)
            logic_traces.push_back(t);
        else if (t->get_type() == SR_CHANNEL_DECODER)
            decoder_traces.push_back(t);
    }

    if (!fft_traces.empty()) {
        if (!_fft_viewport->isVisible()) {
            _fft_viewport->setVisible(true);
            _fft_viewport->clear_measure();
            _viewport_list.push_back(_fft_viewport);
            _vsplitter->refresh();
        }

        for(auto t : fft_traces) {
            t->set_view(this);
            t->set_viewport(_fft_viewport);
            t->set_totalHeight(_fft_viewport->height());
            // The header spans the whole view (both splitter panes); the FFT
            // viewport's geometry is expressed in that same coordinate space,
            // so anchoring the label to the pane's vertical centre keeps the
            // left-panel label lined up with the FFT view it belongs to.
            t->set_v_offset(_fft_viewport->geometry().center().y());
        }
    }
    else {
        _fft_viewport->setVisible(false);
        _vsplitter->refresh();

        // Find the _fft_viewport in the stack
        std::list< QWidget *>::iterator iter = _viewport_list.begin();

        for(unsigned int i = 0; i < _viewport_list.size(); i++, iter++){
            if ((*iter) == _fft_viewport)
                break;
        }

        // Delete the element
        if (iter != _viewport_list.end())
            _viewport_list.erase(iter);
    }

    if (!time_traces.empty() && _time_viewport) {
        for(auto t : time_traces) {
            // A disabled DSO channel still needs a slot when every channel
            // shares one overlaid area (so it keeps a valid, if unused,
            // band), but in split mode it shouldn't reserve a whole row of
            // waveport space that nothing is drawn into.
            bool isDso = (t->signal_type() == SR_CHANNEL_DSO);
            bool occupiesRow = t->enabled() || (isDso && !_dso_split_channels);
            if (occupiesRow)
                total_rows += t->rows_size();
            if (t->rows_size() != 0)
                label_size++;
        }

        // Every DSO channel can end up disabled at once in split mode; avoid
        // a division by zero below.
        total_rows = max(total_rows, 1);

        const double height = (_time_viewport->height()
                               - 2 * actualMargin * label_size) * 1.0 / total_rows;

        if (_device_agent->have_instance() == false){
            assert(false);
        }

        int mode = _device_agent->get_work_mode();

        if (mode == LOGIC) {
            int v;
            bool ret;

            // Minimum row height must accommodate the configured font so that
            // in-trace text (e.g. decoder annotations) is not cut off.
            QFont trace_font;
            trace_font.setPointSizeF(AppConfig::Instance().GetTraceFontSize());
            const int min_row_height = max((int)HeightUnit,
                                           QFontMetrics(trace_font).height() + 4);

            ret = _device_agent->get_config_byte(SR_CONF_MAX_HEIGHT_VALUE, v);
            if (ret) {
                max_height = (v + 1) * HeightUnit;
            }
            if (height < 2*actualMargin) {
                //actualMargin /= 2;
                _signalHeight = max((double)min_row_height, (_time_viewport->height()
                                          - 2 * actualMargin * label_size) * 1.0 / total_rows);
            }
            else {
                _signalHeight = max((double)min_row_height, (height >= max_height) ? max_height : height);
            }

            // Apply the user-controlled vertical scaling so logic signals can
            // grow to use the full window height (see View::vzoom).
            _signalHeight = max((double)min_row_height, _signalHeight * _trace_height_factor);
        }
        else if (_device_agent->get_work_mode() == DSO) {
            // The time pane already excludes the status strip and scrollbars,
            // and shrinks when the FFT pane is shown. Size channels to that
            // visible space without subtracting scrollbar height again.
            _signalHeight = max((double)HeightUnit, (_time_viewport->height()
                             - 2 * actualMargin * label_size) * 1.0 / total_rows);
        }
        else {
            _signalHeight = (int)((height <= 0) ? 1 : height);
        }

        _spanY = _signalHeight + 2 * actualMargin;
        int next_v_offset = actualMargin;

        //Make list by view-index;
        if (mode == LOGIC)
        {
            time_traces.clear();

            std::vector<Trace*> all_traces;

            for(auto t : logic_traces){
                all_traces.push_back(t);
            }

            for(auto t : decoder_traces){
                if (t->get_view_index() != -1)
                    all_traces.push_back(t);
                else
                    time_traces.push_back(t);
            }

            sort(all_traces.begin(), all_traces.end(), compare_trace_view_index);

            for(auto t : all_traces){
                time_traces.push_back(t);
            }
        }

        for(auto t : time_traces) {
            t->set_view(this);
            t->set_viewport(_time_viewport);

            if (t->rows_size() == 0)
                continue;

            // Mirror the total_rows accounting above: a disabled DSO channel
            // in split mode gets no row of its own, so it doesn't leave a
            // block of empty space where nothing is drawn.
            bool isDso = (t->signal_type() == SR_CHANNEL_DSO);
            if (!t->enabled() && isDso && _dso_split_channels){
                t->set_totalHeight(0);
                t->set_v_offset(next_v_offset);
                continue;
            }

            const double traceHeight = _signalHeight*t->rows_size();
            t->set_totalHeight((int)traceHeight);
            t->set_v_offset(next_v_offset + 0.5 * traceHeight + actualMargin);
            next_v_offset += traceHeight + 2 * actualMargin;

            if (t->signal_type() == SR_CHANNEL_DSO)
            {
                auto sig = dynamic_cast<view::DsoSignal*>(t);
                sig->set_scale(sig->get_view_rect().height());
            }
            else if (t->signal_type() == SR_CHANNEL_ANALOG)
            {
                auto sig = dynamic_cast<view::AnalogSignal*>(t);
                sig->set_scale(sig->get_totalHeight());
            }
        }
        _time_viewport->clear_measure();
        _session->update_dso_data_scale();
    }

    // header_updated() sets the scroll range for the new layout. Scale the
    // old position by the change in content height, so the same traces stay
    // at the top when row heights follow the pane height, and the position
    // is unchanged when they don't. Qt clamps it to the new range.
    header_updated();
    restore_v_scroll(old_v_scroll, old_v_content);
    update_scale_offset();
    data_updated();
}

void View::restore_v_scroll(int old_value, int old_content)
{
    QScrollBar *vbar = verticalScrollBar();
    int value = 0;

    if (old_value > 0 && old_content > 0 && vbar->maximum() > 0) {
        const int new_content = vbar->maximum() + vbar->pageStep();
        value = qRound(old_value * (double)new_content / old_content);

        // Scaling can land partway into a channel. Put it back on a
        // channel boundary, as a scroll would.
        if (v_snap_enabled())
            value = snap_v_offset(min(value, vbar->maximum()));
    }

    vbar->setValue(value);
    // setValue() emits nothing if the value is unchanged, but the relayout
    // has reset each trace to its unscrolled offset.
    v_scroll_value_changed(vbar->value());
}

bool View::eventFilter(QObject *object, QEvent *event)
{
	const QEvent::Type type = event->type();
    // The scroll area filters its scroll bars' events too. macOS sends them
    // a StyleChange when the "Show scroll bars" setting changes, so they may
    // only now become overlays. Check once this event is through.
    if (type == QEvent::StyleChange &&
        (object == horizontalScrollBar() || object == verticalScrollBar())) {
        QMetaObject::invokeMethod(this, [this]() { keep_scroll_bars_shown(); },
                                  Qt::QueuedConnection);
        return QObject::eventFilter(object, event);
    }

	if (type == QEvent::MouseMove) {
		const QMouseEvent *const mouse_event = (QMouseEvent*)event;
        if (object == _ruler || object == _time_viewport || object == _fft_viewport) {
            //_hover_point = QPoint(mouse_event->x(), 0);
            double cur_periods = (mouse_event->pos().x() + _x_offset) * _scale / _ruler->get_min_period();
            int integer_x = round(cur_periods) * _ruler->get_min_period() / _scale - _x_offset;
            double cur_deviate_x = qAbs(mouse_event->pos().x() - integer_x);
            if (_device_agent->get_work_mode() == LOGIC &&
                cur_deviate_x < 10)
                _hover_point = QPoint(integer_x, mouse_event->pos().y());
            else
                _hover_point = mouse_event->pos();
        } else if (object == _header)
			_hover_point = QPoint(0, mouse_event->pos().y());
		else
			_hover_point = QPoint(-1, -1);

		hover_point_changed();
	} else if (type == QEvent::Leave) {
		_hover_point = QPoint(-1, -1);
		hover_point_changed();
	}

	return QObject::eventFilter(object, event);
}

bool View::viewportEvent(QEvent *e)
{
	switch(e->type()) {
	case QEvent::Paint:
	case QEvent::MouseButtonPress:
	case QEvent::MouseButtonRelease:
	case QEvent::MouseButtonDblClick:
	case QEvent::MouseMove:
	case QEvent::Wheel:
    case QEvent::Gesture:
		return false;

	default:
		return QAbstractScrollArea::viewportEvent(e);
	}
}

bool View::event(QEvent *event)
{
    const bool handled = QScrollArea::event(event);
    // Overlay scrollbars can appear without resizing the viewport. Refresh
    // after Qt lays them out, as well as when the style or visibility changes.
    if (_viewcenter && _viewbottom &&
        (event->type() == QEvent::LayoutRequest ||
         event->type() == QEvent::StyleChange || event->type() == QEvent::Show))
        update_margins();
    return handled;
}

int View::headerWidth()
{
    int headerWidth = _header->get_nameEditWidth();

    std::vector<Trace*> traces;
    get_traces(ALL_VIEW, traces);

    if (!traces.empty())
    {
        for(auto t : traces){
            int w = t->get_name_width() + t->get_leftWidth() + t->get_rightWidth();
            headerWidth = max(w, headerWidth);
        }
    }

    const QMargins margins = viewportMargins();
    setViewportMargins(headerWidth, get_top_margin(), margins.right(), margins.bottom());

    return headerWidth;
}

void View::resizeEvent(QResizeEvent*)
{
    int width = get_view_width();

    if (width == 0){
        return;
    }

    reconstruct();
    headerWidth();
    update_margins();
    // No update_scroll() here: it would clamp the scroll position against
    // the new pane height with the old trace heights. signals_changed()
    // updates the scroll bars after relaying out the traces.
    signals_changed(NULL);

    if (_device_agent->get_work_mode() == DSO){
        _scale = _session->cur_view_time() / width;
    }

    if (_device_agent->get_work_mode() != DSO)
        _maxscale = _session->cur_sampletime() / (width * MaxViewRate);
    else
        _maxscale = 1e9;

    _scale = min(_scale, _maxscale);

    _ruler->update();
    _header->header_resize();
    set_update(_time_viewport, true);
    set_update(_fft_viewport, true);
    resize();
}

void View::h_scroll_value_changed(int value)
{
	if (_updating_scroll)
		return;

    _preOffset = _x_offset;

	const int range = horizontalScrollBar()->maximum();
	if (range < MaxScrollValue)
        _x_offset = value;
	else
    {
        int64_t length = 0;
        int64_t offset = 0;
		get_scroll_layout(length, offset);
        _x_offset = floor(value * 1.0 / MaxScrollValue * length);
	}

    _x_offset = max(min(_x_offset, get_max_offset()), get_min_offset());

    if (_x_offset != _preOffset) {
        _ruler->update();
        viewport_update();
    }
}

int View::get_status_overlap()
{
    // The status bar is not inside the scroll area's viewport, it floats over
    // the bottom of it and paints an opaque background - get_bottom_margin()
    // only reserves room for it while the fixed FFT pane is showing, and then
    // this comes out as zero. Measure the overlap from the live geometry
    // rather than assuming its height: DSO gives it two measurement rows.
    if (_viewbottom == NULL || _viewcenter == NULL)
        return 0;

    return max(_viewcenter->y() + _viewcenter->height() - _viewbottom->y(), 0);
}

int View::snap_v_offset(int value, int from)
{
    const int max_value = verticalScrollBar()->maximum();

    if (max_value <= 0)
        return 0;

    const int margin = get_signal_margin();

    std::vector<Trace*> traces;
    get_traces(TIME_VIEW, traces);

    // Scroll positions at which the pane's top edge coincides with the start
    // of a trace band, i.e. the trace's own top margin is the first thing
    // shown. Aligning the bottom edge instead (as for a status bar painting
    // over the pane) leaves the top edge partway into a band as soon as the
    // bands differ in height, e.g. with decoder traces, and slices off the
    // high level of the topmost trace. The end of the range stays a stop so
    // the last trace can still be reached.
    std::vector<int> stops;
    stops.push_back(0);
    stops.push_back(max_value);

    for (auto t : traces)
    {
        if (t->enabled() == false || t->get_totalHeight() == 0)
            continue;

        const int band_top = t->get_v_offset_orig()
                             - t->get_totalHeight() / 2 - margin;

        if (band_top > 0 && band_top < max_value)
            stops.push_back(band_top);
    }

    sort(stops.begin(), stops.end());

    int best = stops.front();

    for (auto stop : stops) {
        if (qAbs(stop - value) < qAbs(best - value))
            best = stop;
    }

    // Never undo a step: if the nearest stop is not past the starting
    // position, take the first one that is.
    if (from >= 0 && value > from && best <= from) {
        for (auto stop : stops) {
            if (stop > from) {
                best = stop;
                break;
            }
        }
    }
    else if (from >= 0 && value < from && best >= from) {
        for (auto it = stops.rbegin(); it != stops.rend(); ++it) {
            if (*it < from) {
                best = *it;
                break;
            }
        }
    }

    return best;
}

void View::v_scroll_value_changed(int value)
{
    // Track vertical offset
    _y_offset = value;

    // Only the time-view traces live in the scrollable top pane. The FFT
    // traces sit in the separate, splitter-controlled _fft_viewport whose
    // content is painted at a fixed viewport-relative position, so scrolling
    // them here would drift their header label away from the FFT view.
    std::vector<Trace*> traces;
    get_traces(TIME_VIEW, traces);

    for (auto t : traces) {
        if (t->enabled()) {
            t->update_v_scroll(-value);
        }
    }

    _header->update();
    viewport_update();
}

void View::data_updated()
{
    headerWidth();
    update_margins();

	// Update the scroll bars
	update_scroll();

    // update scale & offset
    update_scale_offset();

	// Repaint the view
    _time_viewport->unshow_wait_trigger();
    set_update(_time_viewport, true);
    set_update(_fft_viewport, true);
    viewport_update();
    _ruler->update();
}

void View::update_margins()
{
    const QMargins margins = viewportMargins();
    const QRect available = _viewcenter->geometry().adjusted(
        -margins.left(), -margins.top(), margins.right(), margins.bottom());

    // Most styles reserve scrollbar space themselves. Overlay styles do not,
    // so reserve only the part of their actual geometry inside that area.
    int right = 0;
    int bottom = 0;
    if (verticalScrollBar()->isVisible()) {
        const QWidget *bar = verticalScrollBar()->parentWidget();
        right = max(0, available.right() - bar->geometry().left() + 1);
    }
    if (horizontalScrollBar()->isVisible()) {
        const QWidget *bar = horizontalScrollBar()->parentWidget();
        bottom = max(0, available.bottom() - bar->geometry().top() + 1);
    }
    const QMargins reserved(margins.left(), get_top_margin(), right,
                            bottom + _viewbottom->height());
    if (reserved != margins)
        setViewportMargins(reserved);

    int width = get_view_width();

    if (width > 0)
    {
        // The time bar, when shown, sits above the ruler. The corner on the
        // left (DevMode) spans both.
        const int bar = timebar_shown() ? TimeBar::BarHeight : 0;
        _timebar->setVisible(bar > 0);
        if (bar > 0)
            _timebar->setGeometry(_viewcenter->x(), 0, width, bar);
        _ruler->setGeometry(_viewcenter->x(), bar,  width, _viewcenter->y() - bar);
        _header->setGeometry(0, _viewcenter->y(), _viewcenter->x(), _viewcenter->height());
        _devmode->setGeometry(0, 0, _viewcenter->x(), _viewcenter->y());
    }

    // Qt has already accounted for the current style's frame and scrollbars.
    // Fill the reserved bottom margin, spanning the header and waveform area.
    const QRect area = _viewcenter->geometry();
    const int left = area.left() - viewportMargins().left();
    _viewbottom->setGeometry(left, area.bottom() + 1,
                            area.right() - left + 1, _viewbottom->height());
}

void View::keep_scroll_bars_shown()
{
    QScrollBar *const bars[] = { horizontalScrollBar(), verticalScrollBar() };
    bool changed = false;

    for (QScrollBar *bar : bars) {
        if (_solid_bar_style != NULL && bar->style() == _solid_bar_style)
            continue;
        // As QAbstractScrollArea asks. Only the System theme can say yes:
        // the other themes' style sheets draw the bars and never do.
        if (!bar->style()->styleHint(QStyle::SH_ScrollBar_Transient, nullptr, bar))
            continue;

        if (_solid_bar_style == NULL) {
            // A separate instance of the application style: a proxy takes
            // over its base style, so it can't wrap the shared one.
            _solid_bar_style = new SolidScrollBarStyle(QApplication::style()->objectName());
            _solid_bar_style->setParent(this);
        }
        bar->setStyle(_solid_bar_style);
        changed = true;
    }

    // Qt lays the bars out again only on its own events. Let it do so now
    // that they take up room, then update_margins() (see event()).
    if (changed)
        QCoreApplication::postEvent(this, new QEvent(QEvent::LayoutRequest));
}

// Showing or hiding the time bar (a mode switch, the display options)
// changes the top margin the next time headerWidth() or update_margins()
// sets the margins, which signals_changed() does after laying out the
// traces for the new mode.
int View::get_top_margin()
{
    return RulerHeight + (timebar_shown() ? TimeBar::BarHeight : 0);
}

bool View::timebar_shown()
{
    return _timebar != NULL
        && AppConfig::Instance().appOptions.showTimeBar
        && _device_agent->have_instance()
        && _device_agent->get_work_mode() == LOGIC;
}

void View::header_updated()
{
    headerWidth();
    update_margins();

    // Update the scroll bars
    update_scroll();

    viewport_update();
    _header->update();
}

// Is there captured logic data to scroll through?
bool View::can_scroll_logic()
{
    return _device_agent->have_instance()
        && _device_agent->get_work_mode() == LOGIC
        && _session->have_view_data()
        && _session->cur_snap_samplerate() > 0
        && get_view_width() > 0;
}

void View::scroll_to_begin()
{
    if (can_scroll_logic())
        set_scale_offset(_scale, get_min_offset());
}

void View::scroll_to_trigger()
{
    if (!can_scroll_logic())
        return;

    // The time ruler counts from here, and the trigger flag is drawn here.
    // Without a trigger it is the first sample.
    const double time = _session->get_trigger_pos() * 1.0 / _session->cur_snap_samplerate();
    set_scale_offset(_scale, (int64_t)floor(time / _scale) - get_view_width() / 2);
}

void View::scroll_to_end()
{
    // The data received so far: less than the whole capture if it was
    // stopped early or is still running.
    if (can_scroll_logic())
        set_scale_offset(_scale, get_logic_lst_data_offset());
}

void View::marker_time_changed()
{
	_ruler->update();
    viewport_update();
}

void View::on_traces_moved()
{
	update_scroll();
    set_update(_time_viewport, true);
    viewport_update();
}

void View::make_cursors_order()
{
    int dex = 1;

    for (auto cursor :  get_cursorList())
    {
        cursor->set_order(dex++);
    }

    dex = 1;
    for (auto cursor :  get_xcursorList())
    {
        cursor->set_order(dex++);
    }
}

void View::add_cursor(QColor color, uint64_t sampleIndex)
{
    (void)color;
    Cursor *newCursor = new Cursor(*this, -1, sampleIndex);
    get_cursorList().push_back(newCursor);
    make_cursors_order();
    cursor_update();
}

void View::add_cursor(uint64_t sampleIndex)
{
    static int lastOrder = 1;
    Cursor *newCursor = new Cursor(*this, lastOrder++, sampleIndex);
    get_cursorList().push_back(newCursor);
    make_cursors_order();
    cursor_update();
}

void View::del_cursor(Cursor* cursor)
{
    assert(cursor);

    get_cursorList().remove(cursor);
    delete cursor;
    make_cursors_order();

    cursor_update();
}

void View::clear_cursors()
{
    auto &lst = get_cursorList();
    for (auto c : lst){
        delete c;
    }

    lst.clear();
}

void View::add_xcursor(double value0, double value1)
{
    static int lastXCursorOrder = 1;
    XCursor *newXCursor = new XCursor(*this, lastXCursorOrder++, value0, value1);
    _xcursorList.push_back(newXCursor);
    make_cursors_order();
    xcursor_update();
}

void View::del_xcursor(XCursor* xcursor)
{
    assert(xcursor);

    _xcursorList.remove(xcursor);
    delete xcursor;
    make_cursors_order();
    xcursor_update();
}

void View::set_cursor_middle(int index)
{
    auto &lst = get_cursorList();
    int size = lst.size();
    assert(index < size);

    int width = get_view_width();
   // if (width > 0);

    auto i = lst.begin();

    while (index-- != 0){
        i++;
    }

    set_scale_offset(_scale, (*i)->index() / (_session->cur_snap_samplerate() * _scale) - (width / 2));
}

void View::set_cursor_middle(Cursor *cursor)
{
    assert(cursor);

    const uint64_t samplerate = _session->cur_snap_samplerate();
    if (samplerate == 0)
        return;

    set_scale_offset(_scale, cursor->index() / (samplerate * _scale) - (get_view_width() / 2));
}

std::vector<MarkerCursor> View::marker_cursors()
{
    std::vector<MarkerCursor> markers;

    if (!_device_agent->have_instance() || _device_agent->get_work_mode() != LOGIC)
        return markers;

    if (_show_search_cursor)
        markers.push_back({_search_cursor, QChar('S')});
    if (_show_trig_cursor)
        markers.push_back({_trig_cursor, QChar('T')});

    return markers;
}

void View::on_measure_updated()
{
    _active_viewport = dynamic_cast<Viewport *>(sender());
    measure_updated();
}

QString View::get_measure(QString option)
{
    if (_active_viewport) {
        return _active_viewport->get_measure(option);
    }
    return Unknown_Str;
}

bool View::time_from_trigger()
{
    return !AppConfig::Instance().appOptions.rulerTimeFromStart
        || _device_agent->get_work_mode() == DSO;
}

uint64_t View::time_origin()
{
    return time_from_trigger() ? _session->get_trigger_pos() : 0;
}

QString View::get_cm_time(int index, bool from_origin)
{
    int64_t sampleIndex = get_cursor_samples(index, from_origin);
    uint64_t sampleRate = _session->cur_snap_samplerate();
    return _ruler->format_real_time(sampleIndex, sampleRate,
                                    !from_origin || time_from_trigger());
}

QString View::get_cm_delta(int index1, int index2)
{
    if (index1 == index2)
        return "0";

    uint64_t samples1 = get_cursor_samples(index1);
    uint64_t samples2 = get_cursor_samples(index2);
    uint64_t delta_sample = (samples1 > samples2) ? samples1 - samples2 : samples2 - samples1;
    return _ruler->format_real_time(delta_sample, _session->cur_snap_samplerate());
}

QString View::get_index_delta(uint64_t start, uint64_t end)
{
    if (start == end)
        return "0";

    uint64_t delta_sample = (start > end) ? start - end : end - start;
    return _ruler->format_real_time(delta_sample, _session->cur_snap_samplerate());
}

int64_t View::get_cursor_samples(int index, bool from_origin)
{
    auto &lst = get_cursorList();
    assert(index < (int)lst.size());

    uint64_t ret = 0;
    int curIndex = 0;
    for (list<Cursor*>::iterator i = lst.begin();
         i != lst.end(); i++) {
        if (index == curIndex) {
            ret = (*i)->index();
            if(from_origin) {
                ret -= time_origin();
            }
        }
        curIndex++;
    }
    return ret;
}

void View::set_measure_en(int enable)
{
    _time_viewport->set_measure_en(enable);
    _fft_viewport->set_measure_en(enable);
}

void View::on_state_changed(bool stop)
{
    if (stop) {
        _time_viewport->stop_trigger_timer();
        _fft_viewport->stop_trigger_timer();
    }
    update_scale_offset();
}

QRect View::get_view_rect()
{
    // In split mode each channel only owns its own row, so returning the
    // first channel's rect here (as the overlaid case does, since every
    // channel's rect is the whole viewport there) would confine cursors,
    // hit-testing, and status text to that single row instead of the whole
    // viewport.
    if (_device_agent->get_work_mode() == DSO && !_dso_split_channels) {
        const auto &sigs = _session->get_signals();
        if(sigs.size() > 0) {
            return sigs[0]->get_view_rect();
        }
    }

    return _viewcenter->rect();
}

int View::get_view_width()
{
    int view_width = 0;
    if (_device_agent->get_work_mode() == DSO) {
        for(auto s : _session->get_signals()) {
            view_width = max(view_width, s->get_view_rect().width());
        }
    }
    else {
        view_width = _viewcenter->width();
    }

    if (view_width == 0){
        view_width = 1;
    }

    return view_width;
}

int View::get_view_height()
{
    int view_height = 0;

    // In split mode each DSO channel's get_view_rect() only spans its own
    // row, so taking the max over channels would drastically undercount the
    // actual visible area (used below to size the vertical scrollbar),
    // making it look like there's a lot more content to scroll to than
    // there really is. Overlaid channels all still share the full viewport
    // height, so this only needs a special case for split mode.
    if (_device_agent->get_work_mode() == DSO && !_dso_split_channels) {
        for(auto s : _session->get_signals()) {
            view_height = max(view_height, s->get_view_rect().height());
        }
    }
    else {
        view_height = _viewcenter->height();
    }

    return view_height;
}

int64_t View::get_min_offset()
{
    int width = get_view_width();
    assert(width > 0);

    if (MaxViewRate > 1)
        return floor(width * (1 - MaxViewRate));
    else
        return 0;
}

int64_t View::get_max_offset()
{
    int width = get_view_width();
    assert(width > 0);

    return ceil((_session->cur_snap_sampletime() / _scale) -
                (width * MaxViewRate));
}

int64_t View::get_logic_lst_data_offset(){
    int width = get_view_width();
    assert(width > 0);

    return ceil((_session->get_logic_data_view_time() / _scale) -
                (width * MaxViewRate));
}

void View::scroll_to_logic_last_data_time()
{
    set_scale_offset(scale(), get_logic_lst_data_offset() + 10);
}

// -- calibration dialog
void View::show_calibration()
{
    if (_cali != NULL){
        _cali->deleteLater();
        _cali = NULL;
    }

    _cali = new pv::dialogs::Calibration(this);
    connect(_cali, SIGNAL(sig_closed()), this, SLOT(on_calibration_closed()));
    _cali->update_device_info();
    _cali->show();
}

void View::on_calibration_closed()
{
    if (_cali != NULL){
        _cali->deleteLater();
        _cali = NULL;
    }
}

void View::hide_calibration()
{
    on_calibration_closed();
}

void View::vDial_updated()
{
    if (_cali != NULL) {
        _cali->update_device_info();
    }

    auto math_trace = _session->get_math_trace();
    if (math_trace && math_trace->enabled()) {
        math_trace->update_vDial();
    }
}

void View::dso_factor_updated()
{
    auto math_trace = _session->get_math_trace();
    if (math_trace && math_trace->enabled()) {
        math_trace->update_vDial();
    }
}

// -- lissajous figure
void View::show_lissajous(bool show)
{
    _show_lissajous = show;
    signals_changed(NULL);
}

void View::set_dso_split_channels(bool split)
{
    _dso_split_channels = split;

    AppConfig &app = AppConfig::Instance();
    if (app.appOptions.dsoSplitChannels != split){
        app.appOptions.dsoSplitChannels = split;
        app.SaveApp();
    }

    signals_changed(NULL);
    viewport_update();
}

void View::show_region(uint64_t start, uint64_t end, bool keep)
{
    assert(start <= end);

    int width = get_view_width();
    if (width == 0){
        return;
    }

    if (keep) {
        set_all_update(true);
        update();
    }
    else if (_session->get_map_zoom() == 0) {
        const double ideal_scale = (end-start) * 2.0 / _session->cur_snap_samplerate() / width;
        const double new_scale = max (min(ideal_scale, _maxscale), _minscale);
        const double new_off = (start + end)  * 0.5 / (_session->cur_snap_samplerate() * new_scale) - (width / 2);
        set_scale_offset(new_scale, new_off);
    }
    else {
        const double new_scale = scale();
        const double new_off = (start + end)  * 0.5 / (_session->cur_snap_samplerate() * new_scale) - (width/ 2);
        set_scale_offset(new_scale, new_off);
    }
}

void View::viewport_update()
{
    _viewcenter->update();
    if (_timebar)
        _timebar->update();
    for(QWidget *viewport : _viewport_list)
        viewport->update();
}

void View::splitterMoved(int pos, int index)
{
    (void)pos;
    (void)index;
    signals_changed(NULL);
}

void View::reload()
{
    clear();

    /*
     * if headerwidth not change, viewport height will not be updated
     * lead to a wrong signal height
     */
    reconstruct();
}

void View::clear()
{
    show_trig_cursor(false);

    if (_device_agent->get_work_mode() != DSO) {
        show_xcursors(false);
    } else {
        if (!get_xcursorList().empty())
            show_xcursors(true);
    }
}

void View::reconstruct()
{
    if (_device_agent->get_work_mode() == DSO)
        _viewbottom->setFixedHeight(DsoStatusHeight);
    else
        _viewbottom->setFixedHeight(StatusHeight);
    headerWidth();
    update_margins();
    _viewbottom->reload();
}

void View::repeat_show()
{
    _viewbottom->update();
}

void View::show_captured_progress(bool triggered, int progress)
{
    _viewbottom->set_capture_status(triggered, progress);
}

bool View::get_dso_trig_moved()
{
    return _time_viewport->get_dso_trig_moved();
}

double View::index2pixel(uint64_t index, bool has_hoff)
{
    const uint64_t rateValue = session().cur_snap_samplerate();
    const double scaleValue = scale();
    const int64_t offsetValue = x_offset();
    const double hoffValue = trig_hoff();

    double pixels = 0;

    const double samples_per_pixel = rateValue * scaleValue;

    if (samples_per_pixel == 0){
        return 0;
    }

    if (has_hoff){
        pixels = index / samples_per_pixel - offsetValue + hoffValue / samples_per_pixel;
    }
    else{
        pixels = index / samples_per_pixel - offsetValue;
    }

    /*
    const double samples_per_pixel = session().cur_snap_samplerate() * scale();
    double pixels;
    if (has_hoff)
        pixels = index/samples_per_pixel - offset() + trig_hoff()/samples_per_pixel;
    else
        pixels = index/samples_per_pixel - offset();
        */

    return pixels;
}

uint64_t View::pixel2index(double pixel)
{
    const uint64_t rateValue = session().cur_snap_samplerate();
    const double scaleValue = scale();
    const int64_t offsetValue = x_offset();
    const double hoffValue = trig_hoff();

    const double samples_per_pixel = rateValue * scaleValue;
    const double index = (pixel + offsetValue) * samples_per_pixel - hoffValue;

    const uint64_t sampleIndex = (uint64_t)std::round(index);

    return sampleIndex;

    //const double samples_per_pixel = session().cur_snap_samplerate() * scale();
    //uint64_t index = (pixel + offset()) * samples_per_pixel - trig_hoff();
}

void View::set_receive_len(uint64_t len)
{
    if (_time_viewport)
        _time_viewport->set_receive_len(len);

    // The received part of the capture grows on the time bar.
    if (_timebar)
        _timebar->update();

    if (_fft_viewport && _session->get_device()->get_work_mode() == DSO)
        _fft_viewport->set_receive_len(len);
}

int View::get_cursor_index_by_key(uint64_t key)
{
    auto &lst = get_cursorList();

    int dex = 0;
    for (auto c : lst){
        if (c->get_key() == key){
            return dex;
        }
        ++dex;
    }
    return -1;
}

void View::check_calibration()
{
     if (_device_agent->get_work_mode() == DSO){
        bool cali = false;
        _device_agent->get_config_bool(SR_CONF_CALI, cali);

        if (cali) {
            show_calibration();
        }
    }
}

void View::set_scale(double scale)
{
    if (scale < _minscale)
        scale = _minscale;
    if (scale > _maxscale)
        scale = _maxscale;

     if (_scale != scale)
     {
        _scale = scale;
        _header->update();
        _ruler->update();
        viewport_update();
        update_scroll();
    }
}

void View::auto_set_max_scale()
{
    const double limitTime = _session->cur_sampletime();
    const int width = get_view_width();

    if (width > 0)
    {
        _maxscale =  limitTime / (width * MaxViewRate);
        set_scale(_maxscale);
    }
}

int  View::get_body_width()
{
    if (_time_viewport != NULL)
        return _time_viewport->width();
    return 0;
}

int  View::get_body_height()
{
     if (_time_viewport != NULL)
        return _time_viewport->height();
    return 0;
}

 void View::update_view_port()
 {
    if (_time_viewport)
        _time_viewport->update(UpdateEventType::UPDATE_EV_GENERIC);
 }

 void View::update_font()
 {
    headerWidth();
 }

void View::check_measure()
{
    _time_viewport->measure();
    _time_viewport->update(UpdateEventType::UPDATE_EV_GENERIC);
}

std::list<Cursor*>& View::get_cursorList()
{
    if (_session->get_device()->get_work_mode() == LOGIC){
        return _logic_cursors;
    }
    else{
        return _dso_cursors;
    }
}

bool View::header_is_draging()
{
    return _header->mouse_is_down();
}

Cursor* View::get_cursor_by_index(int index)
{
    int dex = 0;
    auto &cursors = get_cursorList();

    for (auto c : cursors){
        if (dex == index){
            return c;
        }
        dex++;
    }
    return NULL;
}

// The samples [start, end) that stay when the data before (or after) cursor
// c is deleted: the cursor's own sample stays.
static void kept_range(Cursor *c, bool before, uint64_t &start, uint64_t &end)
{
    start = before ? c->index() : 0;
    end = before ? UINT64_MAX : c->index() + 1;
}

bool View::can_delete_data(Cursor *c, bool before)
{
    if (c == NULL)
        return false;

    uint64_t start;
    uint64_t end;
    kept_range(c, before, start, end);
    return _session->logic_crop_range(start, end);
}

void View::delete_data(Cursor *c, bool before)
{
    if (!can_delete_data(c, before))
        return;

    const QString question = QString(before
        ? L_S(STR_PAGE_MSG, S_ID(IDS_MSG_DELETE_DATA_BEFORE_CURSOR), "Delete the captured data before cursor %1?")
        : L_S(STR_PAGE_MSG, S_ID(IDS_MSG_DELETE_DATA_AFTER_CURSOR), "Delete the captured data after cursor %1?"))
        .arg(c->order());
    const QString info = L_S(STR_PAGE_MSG, S_ID(IDS_MSG_DELETE_DATA_INFO),
        "This cannot be undone. Cursors in the deleted part are removed. "
        "The trigger, the other cursors and the decoders move with the data that stays.");

    if (!MsgBox::Confirm(question, info, NULL, this))
        return;

    // The confirmation ran an event loop: the cursor may be gone.
    auto &cursors = get_cursorList();
    if (std::find(cursors.begin(), cursors.end(), c) == cursors.end())
        return;

    uint64_t start;
    uint64_t end;
    kept_range(c, before, start, end);
    const double samples_per_pixel = _session->cur_snap_samplerate() * _scale;

    // Rounds start and end to what it keeps.
    const data::LogicSnapshot::CropResult result = _session->crop_logic_data(start, end);

    if (result == data::LogicSnapshot::CropNoMemory) {
        MsgBox::Show(L_S(STR_PAGE_MSG, S_ID(IDS_MSG_MALLOC_ERROR), "Malloc Error"),
                     L_S(STR_PAGE_MSG, S_ID(IDS_MSG_DELETE_DATA_NO_MEMORY),
                         "Not enough memory to delete the data. Nothing was changed."),
                     this);
        return;
    }
    if (result != data::LogicSnapshot::CropDone)
        return;

    // Cursors in the deleted part go, the others move with the data.
    for (auto it = cursors.begin(); it != cursors.end(); ) {
        const uint64_t index = (*it)->index();
        if (index < start || index >= end) {
            delete *it;
            it = cursors.erase(it);
        }
        else {
            (*it)->set_index(index - start);
            it++;
        }
    }
    make_cursors_order();

    // The trigger, if it stayed. Without one, the ruler counts from the
    // first sample.
    if (_session->trigd()) {
        _trig_cursor->set_index(_session->get_trigger_pos());
    }
    else {
        _trig_cursor->set_index(0);
        _show_trig_cursor = false;
    }

    if (_search_pos >= start && _search_pos < end) {
        _search_pos -= start;
    }
    else {
        QColor fore(QWidget::palette().color(QWidget::foregroundRole()));
        fore.setAlpha(View::BackAlpha);
        _search_pos = 0;
        _search_hit = false;
        _search_cursor->set_colour(fore);
    }
    _search_cursor->set_index(_search_pos);

    // The same samples stay on screen; data_updated() applies the new
    // timeline, which also limits the zoom and the scroll position.
    if (samples_per_pixel > 0)
        _x_offset -= (int64_t)floor(start / samples_per_pixel);

    _time_viewport->clear_measure();
    data_updated();
    set_all_update(true);
    cursor_update();
    cursor_moved();
}

void View::show_cursor_menu(Cursor *c, const QPoint &pos)
{
    if (c == NULL)
        return;

    QMenu menu(this);
    QAction *before = menu.addAction(QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_DELETE_DATA_BEFORE_CURSOR),
                                                 "Delete data before cursor %1")).arg(c->order()));
    QAction *after = menu.addAction(QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_DELETE_DATA_AFTER_CURSOR),
                                                "Delete data after cursor %1")).arg(c->order()));
    before->setEnabled(can_delete_data(c, true));
    after->setEnabled(can_delete_data(c, false));

    QAction *chosen = menu.exec(pos);

    // The menu ran an event loop: make sure the cursor is still there.
    auto &cursors = get_cursorList();
    if (chosen == NULL || std::find(cursors.begin(), cursors.end(), c) == cursors.end())
        return;

    if (chosen == before)
        delete_data(c, true);
    else if (chosen == after)
        delete_data(c, false);
}

void View::UpdateLanguage()
{

}

void View::UpdateTheme()
{
    // Away from a match, the search cursor is in the theme's foreground
    // colour.
    if (!_search_hit) {
        QColor fore(QWidget::palette().color(QWidget::foregroundRole()));
        fore.setAlpha(View::BackAlpha);
        _search_cursor->set_colour(fore);
        _ruler->update();
        viewport_update();
        marker_cursors_changed();
    }
}

void View::UpdateFont()
{
    update_font();
}

bool View::view_is_ready()
{
    int w = get_view_width();
    return w > 0;
}

} // namespace view
} // namespace pv
