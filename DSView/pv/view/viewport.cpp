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

#include "viewport.h"
#include "ruler.h"

#include "signal.h"
#include "dsosignal.h"
#include "dsldial.h"
#include "logicsignal.h"
#include "analogsignal.h"
#include "spectrumtrace.h"
#include "../data/logicsnapshot.h"
#include "../sigsession.h"
#include "../dialogs/dsomeasure.h"
#include "decodetrace.h"

#include <QMouseEvent>
#include <QStyleOption>
#include <QPainterPath>
#include <math.h>
#include <QWheelEvent>
#include <QScrollBar>
#include <QMenu>
#include <QClipboard>
#include <QGuiApplication>

#include "../config/appconfig.h"
#include "../dsvdef.h"
#include "../appcontrol.h"
#include "../log.h"
#include "../ui/langresource.h"
#include "../ui/fn.h"
#include "lissajoustrace.h"

using namespace std;

namespace pv {
namespace view {

const double Viewport::DragDamping = 1.05;
const double Viewport::MinorDragRateUp = 15;

Viewport::Viewport(View &parent, View_type type) :
    QWidget(&parent),
    _view(parent),
    _type(type),
    _need_update(false),
    _persist_sig(0),
    _persist_pending_ms(0),
    _sample_received(0),
    _action_type(NO_ACTION),
    _measure_type(NO_MEASURE),
    _cur_sample(0),
    _nxt_sample(1),
    _cur_preX(0),
    _cur_aftX(1),
    _cur_midY(0),
    _hover_index(0),
    _hover_hit(false),
    _dso_xm_valid(false),
    _dso_ym_valid(false),
    _waiting_trig(0),
    _dso_trig_moved(false),
    _curs_moved(false),
    _xcurs_moved(false),
    _yscale_hint_active(false),
    _yscale_badge_pressed(false)
{
	setMouseTracking(true);
	setAutoFillBackground(true);
    setBackgroundRole(QPalette::Base);

    //setFixedSize(QSize(600, 400));
    _mm_width_time = View::Unknown_Str;
    _mm_width_samples = View::Unknown_Str;
    _mm_period_time = View::Unknown_Str;
    _mm_period_samples = View::Unknown_Str;
    _mm_freq = View::Unknown_Str;
    _mm_duty = View::Unknown_Str;
    _measure_en = true;
    _edge_hit = false;
    _transfer_started = false;
    _timer_cnt = 0;

    _sample_received = 0;
    _is_checked_trig = false;

    _lst_wait_tigger_time = high_resolution_clock::now();
    _tigger_wait_times = 0;

    // drag inertial
    _drag_strength = 0;
    _drag_timer.setSingleShot(true);

    _cmenu = new QMenu(this);
    QAction *yAction = _cmenu->addAction(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ADD_Y_CURSOR), "Add Y-cursor"));
    QAction *xAction = _cmenu->addAction(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ADD_X_CURSOR), "Add X-cursor"));
    _yAction = yAction;
    _xAction = xAction;

    setContextMenuPolicy(Qt::CustomContextMenu);

    // Repeating tick that animates the transient y-scale badge fade-out.
    _yscale_hint_timer.setSingleShot(false);

    connect(&_trigger_timer, SIGNAL(timeout()),this, SLOT(on_trigger_timer()));
    connect(&_drag_timer, SIGNAL(timeout()),this, SLOT(on_drag_timer()));
    connect(&_yscale_hint_timer, SIGNAL(timeout()),this, SLOT(on_yscale_hint_timeout()));
    connect(yAction, SIGNAL(triggered(bool)), this, SLOT(add_cursor_y()));
    connect(xAction, SIGNAL(triggered(bool)), this, SLOT(add_cursor_x()));
    connect(this, SIGNAL(customContextMenuRequested(const QPoint&)),this, SLOT(show_contextmenu(const QPoint&)));

    ADD_UI(this);
}

Viewport::~Viewport()
{
    REMOVE_UI(this);
}

int Viewport::get_total_height()
{
	int h = 0;
    std::vector<Trace*> traces;
    _view.get_traces(_type, traces);

    for(auto t : traces) {
        h += (int)(t->get_totalHeight());
    }
    h += 2 * View::get_signal_margin();

	return h;
}

QPoint Viewport::get_mouse_point()
{
    return _mouse_point;
}

bool Viewport::event(QEvent *event)
{
    if (event->type() == QEvent::NativeGesture)
        return gestureEvent(static_cast<QNativeGestureEvent*>(event));
    return QWidget::event(event);
}

// Whether a logic channel's row reaches into a viewport of this height.
// Channels scrolled out of view cost as much to paint as the visible ones.
static bool logic_row_in_view(Trace *t, int height)
{
    const int half_height = t->get_totalHeight() / 2 + View::SignalMargin;
    return t->get_y() + half_height >= 0 && t->get_y() - half_height <= height;
}

void Viewport::paintEvent(QPaintEvent *event)
{
    (void)event;

    doPaint();
}

void Viewport::doPaint()
{
    using pv::view::Signal;

    QStyleOption o;
    o.initFrom(this);
    QPainter p(this);
    if (AppConfig::Instance().appOptions.antialias) {
        p.setRenderHint(QPainter::Antialiasing);
        p.setRenderHint(QPainter::TextAntialiasing);
    }
    style()->drawPrimitive(QStyle::PE_Widget, &o, &p, this);

    QFont font = p.font();
    float fSize = AppConfig::Instance().GetTraceFontSize();
    // Grow trace-area text together with the trace height (logic mode).
    fSize *= _view.get_trace_font_scale();
    font.setPointSizeF(fSize);
    p.setFont(font);

    _view.session().check_update();
    QColor fore(QWidget::palette().color(QWidget::foregroundRole()));
    QColor back(QWidget::palette().color(QWidget::backgroundRole()));
    fore.setAlpha(View::ForeAlpha);
    _view.set_back(false);

    std::vector<Trace*> traces;
    _view.get_traces(_type, traces);

    for(auto t : traces){
        if (t->signal_type() == SR_CHANNEL_LOGIC && !logic_row_in_view(t, height()))
            continue;
        t->paint_back(p, 0, _view.get_view_width(), fore, back);
        if (_view.back_ready())
            break;
    }

    int mode = _view.session().get_device()->get_work_mode();

    // Under the traces.
    if (cursor_bands_shown())
        paintCursorBands(p);

    if (mode == LOGIC || _view.session().is_instant())
    {
        if (_view.session().is_init_status())
        {
            paintCursors(p);
        }
        else if (_view.session().is_stopped_status())
        {
            paintSignals(p, fore, back);
        }
        else if (_view.session().is_realtime_refresh())
        {
            _view.session().have_new_realtime_refresh(false); // Try to reset refresh timer.

            if (_view.session().have_view_data() || _view.session().is_instant())
                paintSignals(p, fore, back);
            else
                paintProgress(p, fore, back);
        }
        else if (_view.session().is_running_status()){
            if (_view.session().is_repeat_mode())
            {
                paintSignals(p, fore, back);

                if (!_transfer_started){
                    bool triggered;
                    int captured_progress;

                    if (_view.session().get_capture_status(triggered, captured_progress)){
                        _view.show_captured_progress(triggered, captured_progress);
                    }
                }
            }
            else if (_type == TIME_VIEW) {
                _view.repeat_unshow();
                paintProgress(p, fore, back);
            }
        }
    }
    else {
        paintSignals(p, fore, back);
    }

    for(auto t : traces){
        if (t->enabled())
            t->paint_fore(p, 0, _view.get_view_width(), fore, back);
    }

    if (_view.get_signalHeight() != _curSignalHeight)
            _curSignalHeight = _view.get_signalHeight();

    paintYScaleBadge(p, fore, back);

	p.end();
}

void Viewport::paintCursors(QPainter &p)
{
    const QRect xrect = _view.get_view_rect();
    auto &cursor_list = _view.get_cursorList();

    if (_view.cursors_shown() && _type == TIME_VIEW) {

        for (auto cursor : cursor_list) {
            const int64_t cursorX = _view.index2pixel(cursor->index());
            if (xrect.contains(_view.hover_point().x(), _view.hover_point().y()) &&
                    qAbs(cursorX - _view.hover_point().x()) <= HitCursorMargin)
                cursor->paint(p, xrect, 1, _view.session().is_stopped_status());
            else
                cursor->paint(p, xrect, 0, _view.session().is_stopped_status());
        }
    }
}

bool Viewport::cursor_bands_shown()
{
    return _type == TIME_VIEW
        && AppConfig::Instance().appOptions.cursorDeltaBand
        && _view.cursors_shown()
        && _view.session().get_device()->get_work_mode() == LOGIC
        && _view.session().cur_snap_samplerate() > 0;
}

void Viewport::paintCursorBands(QPainter &p)
{
    const bool has_hoff = _view.session().is_stopped_status();
    auto &cursor_list = _view.get_cursorList();
    auto i = cursor_list.begin();

    while (i != cursor_list.end()) {
        Cursor *c1 = *i++;
        if (i == cursor_list.end())
            break;
        Cursor *c2 = *i++;

        double x1 = _view.index2pixel(c1->index(), has_hoff);
        double x2 = _view.index2pixel(c2->index(), has_hoff);
        if (x1 > x2)
            std::swap(x1, x2);
        if (x2 < 0 || x1 > width())
            continue;

        QColor colour = Ruler::GetColorByCursorOrder(c1->order());
        colour.setAlpha(36);
        p.fillRect(QRectF(x1, 0, x2 - x1, height()), colour);
    }
}

void Viewport::paintTriggerLine(QPainter &p, const QRect &rect)
{
    const double x = _view.index2pixel(_view.get_trig_cursor()->index(), false);
    if (x < 0 || x > rect.right())
        return;

    p.save();
    // A solid line, with a small flag at the top, stands out from the
    // dashed cursor and guide lines.
    const QColor trig = View::TriggerColour();
    QPen pen(trig, 1.5);
    pen.setCosmetic(true);
    p.setPen(pen);
    p.drawLine(QPointF(x, 0), QPointF(x, rect.bottom()));

    const QPointF flag[] = {
        QPointF(x - 5, 0), QPointF(x + 5, 0), QPointF(x, 6)
    };
    p.setPen(Qt::NoPen);
    p.setBrush(trig);
    p.drawPolygon(flag, 3);
    p.restore();
}

void Viewport::paintYScaleBadge(QPainter &p, QColor fore, QColor back)
{
    // Only meaningful for the logic trace window, where vzoom() applies.
    if (_type != TIME_VIEW ||
        _view.session().get_device()->get_work_mode() != LOGIC) {
        _yscale_badge_rect = QRect();
        return;
    }

    // Shown transiently after a vertical zoom / reset, then fades out.
    if (!_yscale_hint_active) {
        _yscale_badge_rect = QRect();
        return;
    }

    // Full opacity, then a linear fade over the last YScaleBadgeFadeMs.
    const qint64 elapsed = _yscale_hint_clock.elapsed();
    const qint64 fade_start = YScaleBadgeDurationMs - YScaleBadgeFadeMs;
    double opacity = 1.0;
    if (elapsed > fade_start)
        opacity = max(0.0, 1.0 - double(elapsed - fade_start) / YScaleBadgeFadeMs);

    const double factor = _view.get_trace_height_factor();
    const QString text = QString("Y-scale %1x").arg(factor, 0, 'f', 2);
    const QString glyph = QString::fromUtf8(" \xE2\x9F\xB2"); // U+27F2 reset arrow

    QFont font = p.font();
    font.setPointSizeF(AppConfig::Instance().GetTraceFontSize());
    const QFontMetrics fm(font);

    const int padX = 8;
    const int padY = 4;
    const int textW = fm.horizontalAdvance(text + glyph);
    const int textH = fm.height();

    const QRect view_rect = _view.get_view_rect();
    const int margin = 6;
    QRect badge(view_rect.right() - textW - 2 * padX - margin,
                view_rect.top() + margin,
                textW + 2 * padX,
                textH + 2 * padY);

    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setOpacity(opacity);
    p.setFont(font);

    QColor bg = back;
    bg.setAlpha(220);
    p.setPen(QPen(View::Blue, 1));
    p.setBrush(bg);
    p.drawRoundedRect(badge, 4, 4);

    fore.setAlpha(255);
    p.setPen(fore);
    p.drawText(QRect(badge.left() + padX, badge.top(), fm.horizontalAdvance(text) + 1, badge.height()),
               Qt::AlignVCenter | Qt::AlignLeft, text);
    p.setPen(View::Blue);
    p.drawText(QRect(badge.left() + padX + fm.horizontalAdvance(text), badge.top(),
                     fm.horizontalAdvance(glyph) + padX, badge.height()),
               Qt::AlignVCenter | Qt::AlignLeft, glyph);

    p.restore();

    // Store hit-area so a click resets the y-scale (#5).
    _yscale_badge_rect = badge;
}

// Hash of everything that decides where a DSO frame lands in the viewport. A
// change means the persistence ghosts no longer line up and must be dropped.
quint64 Viewport::dso_persist_signature() const
{
    quint64 h = 1469598103934665603ULL;
    auto mix = [&h](quint64 v) { h = (h ^ v) * 1099511628211ULL; };

    // Horizontal scale/offset are excluded: ghosts get remapped on zoom/pan.
    mix((quint64)_view.y_offset());
    mix((quint64)_view.get_signalHeight());
    mix((quint64)width() << 32 | (quint64)height());

    std::vector<Trace*> traces;
    _view.get_traces(_type, traces);
    for (auto t : traces) {
        mix(t->enabled());
        mix(t->signal_type());
        if (t->signal_type() == SR_CHANNEL_DSO) {
            DsoSignal *dso = static_cast<DsoSignal*>(t);
            mix(dso->get_vDialValue());
            mix((quint64)dso->get_zero_vpos());
            mix((quint64)dso->get_hw_offset());
            mix((quint64)t->get_view_rect().top());
            mix((quint64)t->get_view_rect().height());
        }
    }
    return h;
}

void Viewport::paintSignals(QPainter &p, QColor fore, QColor back)
{
    std::vector<Trace*> traces;
    _view.get_traces(_type, traces);

    if (_view.session().get_device()->get_work_mode() == LOGIC)
    {
        bool bFirst = true;
        uint64_t end_align_sample;

        for(auto t : traces){
            if (t->enabled()){

                if (t->signal_type() == SR_CHANNEL_LOGIC)
                {
                    LogicSignal *logic_signal = (LogicSignal*)t;

                    if (bFirst) {
                        end_align_sample = logic_signal->data()->get_ring_sample_count();
                        bFirst = false;
                    }

                    if (!logic_row_in_view(t, height()))
                        continue;

                    logic_signal->paint_mid_align_sample(p, 0, t->get_view_rect().right(), fore, back, end_align_sample);
                }
                else{
                    t->paint_mid(p, 0, t->get_view_rect().right(), fore, back);
                }
            }
        }
    }
    else {
        // Render the cache at device resolution, preventing aliasing through
        // integer upscaling on non-integer-scale displays.
        const qreal dpr = devicePixelRatioF();
        const QSize pixmap_size = size() * dpr;

        if (_view.scale() != _curScale ||
            _view.x_offset() != _curOffset ||
            _view.get_signalHeight() != _curSignalHeight ||
            _view.y_offset() != _curYOffset ||
            _pixmap.size() != pixmap_size ||
            _pixmap.devicePixelRatio() != dpr ||
            _need_update) {
            _curScale = _view.scale();
            _curOffset = _view.x_offset();
            _curSignalHeight = _view.get_signalHeight();
            _curYOffset = _view.y_offset();

            // Persistence: the frame being replaced becomes a fading ghost.
            // Ghosts are dropped whenever the view or channel scaling changed.
            const int persist_ms = AppConfig::Instance().appOptions.dsoPersistenceMs;
            const quint64 persist_sig = dso_persist_signature();
            if (persist_ms > 0 && _view.session().get_device()->get_work_mode() == DSO) {
                if (persist_sig == _persist_sig && _persist_pixmap.size() == pixmap_size &&
                    (_persist_scale != _view.scale() || _persist_x_offset != _view.x_offset())) {
                    // Horizontal zoom/pan: remap the ghosts instead of dropping them.
                    // Pixel x maps to (x + x_offset) * scale in sample units.
                    const double k = _persist_scale / _view.scale();
                    const double dx = ((double)_persist_x_offset * _persist_scale) / _view.scale()
                                      - (double)_view.x_offset();
                    QPixmap moved(pixmap_size);
                    moved.setDevicePixelRatio(dpr);
                    moved.fill(Qt::transparent);
                    QPainter mp(&moved);
                    mp.setRenderHint(QPainter::SmoothPixmapTransform, true);
                    mp.translate(dx, 0);
                    mp.scale(k, 1.0);
                    mp.drawPixmap(0, 0, _persist_pixmap);
                    mp.end();
                    _persist_pixmap = moved;
                }
                if (persist_sig != _persist_sig || _persist_pixmap.size() != pixmap_size ||
                    _persist_pixmap.devicePixelRatio() != dpr || _pixmap.isNull()) {
                    _persist_pixmap = QPixmap(pixmap_size);
                    _persist_pixmap.setDevicePixelRatio(dpr);
                    _persist_pixmap.fill(Qt::transparent);
                    _persist_pending_ms = 0;
                }
                else {
                    // Fade in coarse steps: 8-bit alpha stalls on tiny per-frame factors.
                    _persist_pending_ms += _persist_clock.isValid() ? _persist_clock.elapsed() : 0;
                    const double factor = exp(-(double)_persist_pending_ms / persist_ms);
                    QPainter gp(&_persist_pixmap);
                    if (factor <= 0.92) {
                        gp.setCompositionMode(QPainter::CompositionMode_DestinationIn);
                        gp.fillRect(_persist_pixmap.rect(), QColor(0, 0, 0, qRound(factor * 255)));
                        gp.setCompositionMode(QPainter::CompositionMode_SourceOver);
                        _persist_pending_ms = 0;
                    }
                    gp.drawPixmap(0, 0, _pixmap);
                }
                _persist_sig = persist_sig;
                _persist_scale = _view.scale();
                _persist_x_offset = _view.x_offset();
                _persist_clock.restart();
            }
            else if (!_persist_pixmap.isNull()) {
                _persist_pixmap = QPixmap();
                _persist_clock.invalidate();
            }

            _pixmap = QPixmap(pixmap_size);
            _pixmap.setDevicePixelRatio(dpr);
            _pixmap.fill(Qt::transparent);

            QPainter dbp(&_pixmap);
            dbp.setRenderHint(QPainter::Antialiasing, AppConfig::Instance().appOptions.antialias);

            bool isLissa = false;

            if (_view.session().get_device()->get_work_mode() == DSO)
            {
                auto lis_trace = _view.session().get_lissajous_trace();
                if (lis_trace && lis_trace->enabled()){
                    isLissa = true;
                }
            }

            for(auto t : traces)
            {
                if (t->enabled())
                {
                    if (isLissa && t->signal_type() == SR_CHANNEL_DSO)
                        continue;
                    if (isLissa && t->signal_type() == SR_CHANNEL_MATH)
                        continue;

                    t->paint_mid(dbp, 0, t->get_view_rect().right(), fore, back);
                }
            }
            _need_update = false;
        }
        if (!_persist_pixmap.isNull() && AppConfig::Instance().appOptions.dsoPersistenceMs > 0)
            p.drawPixmap(0, 0, _persist_pixmap);
        p.drawPixmap(0, 0, _pixmap);
    }

    // frozen reference waveforms, overlaid on top of the live traces
    paint_ref_waves(p);

    // plot cursors
    paintCursors(p);

    const QRect xrect = _view.get_view_rect();

    if (_view.xcursors_shown() && _type == TIME_VIEW) {
        auto &xcursor_list = _view.get_xcursorList();
        auto i = xcursor_list.begin();
        int index = 0;
        bool hovered = false;

        while (i != xcursor_list.end()) {
            const double cursorX  = xrect.left() + (*i)->value(XCursor::XCur_Y)*xrect.width();
            const double cursorY0 = xrect.top() + (*i)->value(XCursor::XCur_X0)*xrect.height();
            const double cursorY1 = xrect.top() + (*i)->value(XCursor::XCur_X1)*xrect.height();

            if (!hovered && ((*i)->get_close_rect(xrect).contains(_view.hover_point()) ||
                             (*i)->get_map_rect(xrect).contains(_view.hover_point()))) {
                (*i)->paint(p, xrect, XCursor::XCur_All);
                hovered = true;
            }
            else if(!hovered && xrect.contains(_view.hover_point())) {
                if (qAbs(cursorX - _view.hover_point().x()) <= HitCursorMargin &&
                    _view.hover_point().y() > min(cursorY0, cursorY1) &&
                    _view.hover_point().y() < max(cursorY0, cursorY1)) {
                    (*i)->paint(p, xrect, XCursor::XCur_Y);
                    hovered = true;
                }
                else if (qAbs(cursorY0 - _view.hover_point().y()) <= HitCursorMargin) {
                    (*i)->paint(p, xrect, XCursor::XCur_X0);
                    hovered = true;
                }
                else if (qAbs(cursorY1 - _view.hover_point().y()) <= HitCursorMargin) {
                    (*i)->paint(p, xrect, XCursor::XCur_X1);
                    hovered = true;
                }
                else {
                    (*i)->paint(p, xrect, XCursor::XCur_None);
                }
            }
            else {
                (*i)->paint(p, xrect, XCursor::XCur_None);
            }

            i++;
            index++;
        }
    }

    if (_type == TIME_VIEW) {
        if (_view.trig_cursor_shown()) {
            if (AppConfig::Instance().appOptions.triggerLine
                && _view.session().get_device()->get_work_mode() == LOGIC)
                paintTriggerLine(p, xrect);
            else
                _view.get_trig_cursor()->paint(p, xrect, 0, false);
        }
        if (_view.search_cursor_shown()) {
            const int64_t searchX = _view.index2pixel(_view.get_search_cursor()->index());
            if (xrect.contains(_view.hover_point().x(), _view.hover_point().y()) &&
                    qAbs(searchX - _view.hover_point().x()) <= HitCursorMargin)
                _view.get_search_cursor()->paint(p, xrect, 1, -1);
            else
                _view.get_search_cursor()->paint(p, xrect, 0, -1);
        }

        // plot zoom rect
        if (_action_type == LOGIC_ZOOM) {
            p.setPen(Qt::NoPen);
            p.setBrush(View::TransparentLightBlue);
            p.drawRect(QRectF(_mouse_down_point, _mouse_point));
        }

        //plot measure arrow
        paintMeasure(p, fore, back);

        //plot trigger information
        if (_view.session().get_device()->get_work_mode() == DSO
            && _view.session().is_running_status())
        {
            int type;
            bool roll = false;
            QString type_str="";
            bool ret = false;

            _view.session().get_device()->get_config_bool(SR_CONF_ROLL, roll);

            ret = _view.session().get_device()->get_config_byte(SR_CONF_TRIGGER_SOURCE, type);
            if (ret) {
                bool bDot = false;

                if (type == DSO_TRIGGER_AUTO && roll) {
                    type_str = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_AUTO_ROLL), "Auto(Roll)");

                    if (_view.session().is_instant()){
                        type_str += ", ";
                        type_str += L_S(STR_PAGE_DLG, S_ID(IDS_DLG_VIEW_CAPTURE), "Capturing");
                        bDot = true;
                    }
                }
                else if (type == DSO_TRIGGER_AUTO && !_view.session().trigd()) {
                    type_str = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_AUTO), "Auto");

                    if (_view.session().is_instant()){
                        type_str += ", ";
                        type_str += L_S(STR_PAGE_DLG, S_ID(IDS_DLG_VIEW_CAPTURE), "Capturing");
                        bDot = true;
                    }
                }
                else if (_waiting_trig > 0) {
                    type_str = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_WAITING_TRIG), "Waiting Trig");
                    bDot = true;
                }
                else {
                    type_str = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_D), "Trig'd");
                }

                if (bDot)
                {
                    for (int i = 0; i < _tigger_wait_times; i++){
                        type_str += ".";
                    }

                    high_resolution_clock::time_point cur_time = high_resolution_clock::now();
                    milliseconds timeInterval = std::chrono::duration_cast<milliseconds>(cur_time - _lst_wait_tigger_time);
                    int64_t time_keep =  timeInterval.count();

                    if (time_keep >= 500){
                        _tigger_wait_times++;
                        _lst_wait_tigger_time = cur_time;
                    }

                    if (_tigger_wait_times > 4)
                        _tigger_wait_times = 0;
                }
            }
            p.setPen(fore);
            p.drawText(_view.get_view_rect(), Qt::AlignLeft | Qt::AlignTop, type_str);

            if (_view.session().get_device()->is_hardware())
            {
                if (_view.session().dso_data_is_out_off_range()){
                    QString data_status = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_DATA_OUT_OFF_RANGE), "Data out of range");
                    data_status += "! ";
                    p.setPen(QColor(255,0,0,200));
                    p.drawText(_view.get_view_rect(), Qt::AlignRight | Qt::AlignTop, data_status);
                    p.setPen(fore);
                }
            }
        }
    }
}

void Viewport::paint_ref_waves(QPainter &p)
{
    if (_type != TIME_VIEW)
        return;
    if (_view.session().get_device()->get_work_mode() != DSO)
        return;

    auto &refs = _view.session().get_ref_waves();
    if (refs.empty())
        return;

    std::vector<Trace*> traces;
    _view.get_traces(TIME_VIEW, traces);

    const double vscale = _view.scale();
    const int64_t x_offset = _view.x_offset();
    const double trig_hoff = _view.trig_hoff();
    const int left = 0;
    const int width = _view.get_view_width();

    if (vscale <= 0)
        return;

    // Below this many pixels per sample the dash pattern gets eaten by the
    // per-sample vertical zig-zag and the line turns into noise, so dense
    // data is decimated to one min/max pair per pixel column and drawn solid.
    const double DashMinPixelsPerSample = 3.0;

    const QFontMetrics fm(p.font());
    // Labels already drawn per source channel, so several references of the
    // same channel stack instead of overprinting each other.
    std::vector<int> label_rows;

    for (auto &rw : refs) {
        DsoSignal *sig = NULL;
        for (auto t : traces) {
            if (t->signal_type() == SR_CHANNEL_DSO && t->get_index() == rw.index) {
                sig = (DsoSignal*)t;
                break;
            }
        }
        if (sig == NULL || !sig->enabled())
            continue;

        const int64_t n = (int64_t)rw.samples.size();
        if (n < 2 || rw.samplerate <= 0 || rw.mv_per_code <= 0)
            continue;

        const QRect vrect = sig->get_view_rect();
        dslDial *vdial = sig->get_vDial();
        if (vdial == NULL || vrect.height() <= 0)
            continue;
        const double mv_per_div = (double)vdial->get_value() * vdial->get_factor();
        if (mv_per_div <= 0)
            continue;

        // Map the stored codes through their capture-time calibration onto
        // the channel's current V/div: y = zeroY - mV * pixels_per_mV.
        const double px_per_code =
            rw.mv_per_code * vrect.height() / (DS_CONF_DSO_VDIVS * mv_per_div);
        const float zeroY = sig->get_zero_vpos();
        const float top = vrect.top();
        const float bottom = vrect.bottom();

        const double samples_per_pixel = rw.samplerate * vscale;
        if (samples_per_pixel <= 0)
            continue;
        const double pixels_per_sample = 1.0 / samples_per_pixel;
        const int64_t last_sample = n - 1;
        const double start = x_offset * samples_per_pixel - trig_hoff;
        const double end = start + samples_per_pixel * width;
        const int64_t start_sample =
            min(max((int64_t)floor(start), (int64_t)0), last_sample);
        const int64_t end_sample =
            min(max((int64_t)ceil(end) + 1, (int64_t)0), last_sample);
        if (end_sample <= start_sample)
            continue;

        const int64_t count = end_sample - start_sample + 1;
        const bool dense = pixels_per_sample < DashMinPixelsPerSample;
        // Dense data emits at most one min/max pair per pixel column.
        const int64_t capacity = dense ? min(2 * count, 2 * (int64_t)width + 16)
                                       : count;
        // Reuse the scratch buffer across calls/waves instead of a fresh
        // heap array every repaint - resize() only reallocates when growing
        // past the buffer's current capacity.
        if (_ref_wave_points.size() < capacity)
            _ref_wave_points.resize(capacity);
        QPointF *points = _ref_wave_points.data();
        QPointF *point = points;
        const QPointF *const points_end = points + capacity;
        float x = (start_sample / samples_per_pixel - x_offset) + left
                  + trig_hoff * pixels_per_sample;

        const auto code_to_y = [&](uint8_t code) {
            const float y = zeroY + (code - rw.hw_offset) * px_per_code;
            return min(max(top, y), bottom);
        };

        if (!dense) {
            for (int64_t s = start_sample; s <= end_sample; s++) {
                *point++ = QPointF(x, code_to_y(rw.samples[s]));
                x += pixels_per_sample;
            }
        } else {
            int col = 0;
            bool have_col = false;
            float ymin = 0, ymax = 0;
            float last_y = 0;
            bool have_last = false;

            // Emit the column's extremes, nearest one first, so the polyline
            // joins neighbouring columns without crossing diagonals.
            const auto flush = [&]() {
                if (!have_col || point + 2 > points_end)
                    return;
                float a = ymin, b = ymax;
                if (have_last && fabs(last_y - b) < fabs(last_y - a))
                    std::swap(a, b);
                *point++ = QPointF(col, a);
                if (b != a)
                    *point++ = QPointF(col, b);
                last_y = b;
                have_last = true;
            };

            for (int64_t s = start_sample; s <= end_sample; s++) {
                const float y = code_to_y(rw.samples[s]);
                const int c = (int)floor(x);
                if (!have_col || c != col) {
                    flush();
                    col = c;
                    ymin = ymax = y;
                    have_col = true;
                } else {
                    ymin = min(ymin, y);
                    ymax = max(ymax, y);
                }
                x += pixels_per_sample;
            }
            flush();
        }

        QColor c = rw.colour;
        c.setAlpha(130);     // 80% transparent
        QPen pen(c, AppConfig::Instance().appOptions.dsoSignalLineWidth);
        if (!dense) {
            // Qt::DashLine is 4 on / 2 off, which reads as almost solid next
            // to the live trace. Equal dash and gap instead; the pattern is in
            // units of the pen width, so it keeps its look at any line width.
            pen.setDashPattern({5, 5});
        }
        p.setPen(pen);
        p.drawPolyline(points, point - points);

        // Label the reference near its left end, one text row per reference
        // already labelled on this channel.
        if ((int)label_rows.size() <= rw.index)
            label_rows.resize(rw.index + 1, 0);
        const int row = label_rows[rw.index]++;
        c.setAlpha(230);
        p.setPen(QPen(c));
        p.drawText(QPointF(left + 4, top + fm.ascent() + 2 + row * fm.height()),
                   rw.name);
    }
}

void Viewport::get_captured_progress(double &progress, int &progress100)
{
    const uint64_t sample_limits = _view.session().cur_samplelimits();
    progress = -(_sample_received * 1.0 / sample_limits * 360 * 16);
    progress100 = ceil(progress / -3.6 / 16);
}

void Viewport::paintProgress(QPainter &p, QColor fore, QColor back)
{
    (void)back;

    if (_view.session().get_device()->get_work_mode() == LOGIC
        && _view.session().is_repeat_mode()){
        return;
    }

    using pv::view::Signal;

    double progress = 0;
    int progress100 = 0;
    int captured_progress = 0;

    get_captured_progress(progress, progress100);

    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(Qt::gray);
    p.setBrush(Qt::NoBrush);
    const QPoint cenPos = QPoint(_view.get_view_width() / 2, height() / 2);
    const int radius = min(0.3 * _view.get_view_width(), 0.3 * height());
    p.drawEllipse(cenPos, radius - 2, radius - 2);
    p.setPen(QPen(View::Green, 4, Qt::SolidLine));
    p.drawArc(cenPos.x() - radius, cenPos.y() - radius, 2* radius, 2 * radius, 180 * 16, progress);

    p.setPen(Qt::gray);

    const QPoint logoPoints[] = {
        QPoint(cenPos.x() - 0.75 * radius, cenPos.y()),
        QPoint(cenPos.x() - 0.75 * radius, cenPos.y() + 0.15 * radius),
        QPoint(cenPos.x() - 0.6 * radius, cenPos.y()),
        QPoint(cenPos.x() - 0.6 * radius, cenPos.y() + 0.3 * radius),
        QPoint(cenPos.x() - 0.45 * radius, cenPos.y()),
        QPoint(cenPos.x() - 0.45 * radius, cenPos.y() + 0.45 * radius),
        QPoint(cenPos.x() - 0.3 * radius, cenPos.y()),
        QPoint(cenPos.x() - 0.3 * radius, cenPos.y() + 0.3 * radius),
        QPoint(cenPos.x() - 0.15 * radius, cenPos.y()),
        QPoint(cenPos.x() - 0.15 * radius, cenPos.y() + 0.15 * radius),
        QPoint(cenPos.x() + 0.15 * radius, cenPos.y()),
        QPoint(cenPos.x() + 0.15 * radius, cenPos.y() - 0.15 * radius),
        QPoint(cenPos.x() + 0.3 * radius, cenPos.y()),
        QPoint(cenPos.x() + 0.3 * radius, cenPos.y() - 0.3 * radius),
        QPoint(cenPos.x() + 0.45 * radius, cenPos.y()),
        QPoint(cenPos.x() + 0.45 * radius, cenPos.y() - 0.45 * radius),
        QPoint(cenPos.x() + 0.6 * radius, cenPos.y()),
        QPoint(cenPos.x() + 0.6 * radius, cenPos.y() - 0.3 * radius),
        QPoint(cenPos.x() + 0.75 * radius, cenPos.y()),
        QPoint(cenPos.x() + 0.75 * radius, cenPos.y() - 0.15 * radius)
    };

    const int logoRadius = 10;
    p.drawLine(logoPoints[0], logoPoints[1]);
    p.drawLine(logoPoints[2], logoPoints[3]);
    p.drawLine(logoPoints[4], logoPoints[5]);
    p.drawLine(logoPoints[6], logoPoints[7]);
    p.drawLine(logoPoints[8], logoPoints[9]);
    p.drawLine(logoPoints[10], logoPoints[11]);
    p.drawLine(logoPoints[12], logoPoints[13]);
    p.drawLine(logoPoints[14], logoPoints[15]);
    p.drawLine(logoPoints[16], logoPoints[17]);
    p.drawLine(logoPoints[18], logoPoints[19]);
    p.drawEllipse(logoPoints[1].x() - 0.5 * logoRadius, logoPoints[1].y(),
            logoRadius, logoRadius);
    p.drawEllipse(logoPoints[3].x() - 0.5 * logoRadius, logoPoints[3].y(),
            logoRadius, logoRadius);
    p.drawEllipse(logoPoints[5].x() - 0.5 * logoRadius, logoPoints[5].y(),
            logoRadius, logoRadius);
    p.drawEllipse(logoPoints[7].x() - 0.5 * logoRadius, logoPoints[7].y(),
            logoRadius, logoRadius);
    p.drawEllipse(logoPoints[9].x() - 0.5 * logoRadius, logoPoints[9].y(),
            logoRadius, logoRadius);
    p.drawEllipse(logoPoints[11].x() - 0.5 * logoRadius, logoPoints[11].y() - logoRadius,
            logoRadius, logoRadius);
    p.drawEllipse(logoPoints[13].x() - 0.5 * logoRadius, logoPoints[13].y() - logoRadius,
            logoRadius, logoRadius);
    p.drawEllipse(logoPoints[15].x() - 0.5 * logoRadius, logoPoints[15].y() - logoRadius,
            logoRadius, logoRadius);
    p.drawEllipse(logoPoints[17].x() - 0.5 * logoRadius, logoPoints[17].y() - logoRadius,
            logoRadius, logoRadius);
    p.drawEllipse(logoPoints[19].x() - 0.5 * logoRadius, logoPoints[19].y() - logoRadius,
            logoRadius, logoRadius);

    if (!_transfer_started) {
        const int width = _view.get_view_width();
        const QPoint cenLeftPos = QPoint(width / 2 - 0.05 * width, height() / 2);
        const QPoint cenRightPos = QPoint(width / 2 + 0.05 * width, height() / 2);
        const int trigger_radius = min(0.02 * width, 0.02 * height());

        QColor foreBack = fore;
        foreBack.setAlpha(View::BackAlpha);
        p.setPen(Qt::NoPen);
        p.setBrush((_timer_cnt % 3) == 0 ? fore : foreBack);
        p.drawEllipse(cenLeftPos, trigger_radius, trigger_radius);
        p.setBrush((_timer_cnt % 3) == 1 ? fore : foreBack);
        p.drawEllipse(cenPos, trigger_radius, trigger_radius);
        p.setBrush((_timer_cnt % 3) == 2 ? fore : foreBack);
        p.drawEllipse(cenRightPos, trigger_radius, trigger_radius);

        bool triggered;

        if (_view.session().get_capture_status(triggered, captured_progress)){
            p.setPen(View::Blue);

            QFont font = p.font();
            float fSize = AppConfig::Instance().appOptions.fontSize;
            if (fSize > 10)
                fSize = 10;
            font.setPointSizeF(fSize);
            p.setFont(font);

            QRect status_rect = QRect(cenPos.x() - radius, cenPos.y() + radius * 0.4, radius * 2, radius * 0.5);

            if (triggered) {
                p.drawText(status_rect,
                           Qt::AlignCenter | Qt::AlignVCenter,
                           L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIGGERED), "Triggered! ") + QString::number(captured_progress)
                           + L_S(STR_PAGE_DLG, S_ID(IDS_DLG_CAPTURED), "% Captured"));
            }
            else {
                p.drawText(status_rect,
                           Qt::AlignCenter | Qt::AlignVCenter,
                           L_S(STR_PAGE_DLG, S_ID(IDS_DLG_WAITING_FOR_TRIGGER), "Waiting for Trigger! ") + QString::number(captured_progress)
                           + L_S(STR_PAGE_DLG, S_ID(IDS_DLG_CAPTURED), "% Captured"));
            }

            prgRate(captured_progress);
        }

    }
    else {
        p.setPen(View::Green);
        QFont font=p.font();
        font.setPointSize(50);
        font.setBold(true);
        p.setFont(font);

        p.drawText(_view.get_view_rect(), Qt::AlignCenter | Qt::AlignVCenter, QString::number(progress100)+"%");
        prgRate(progress100);
    }

    p.setPen(QPen(View::Blue, 4, Qt::SolidLine));
    const int int_radius = max(radius - 4, 0);
    p.drawArc(cenPos.x() - int_radius, cenPos.y() - int_radius, 2* int_radius, 2 * int_radius, 180 * 16, -captured_progress*3.6*16);
    QFont font;
    p.setFont(font);

    p.setRenderHint(QPainter::Antialiasing, false);
}

void Viewport::mousePressEvent(QMouseEvent *event)
{
	assert(event);

	_mouse_down_point = event->pos();
    _drag_last_mouse_pos = _mouse_down_point;
	_mouse_down_offset = QPoint(_view.x_offset(), _view.y_offset());
    _drag_strength = 0;
    _drag_timer.stop();
    _elapsed_time.restart();
    _drag_delta_t = 0;
    _drag_delta_x = 0;

    // Click on the y-scale badge resets the vertical zoom (logic mode).
    // The matching release is swallowed so it doesn't hit the trace below.
    if (_action_type == NO_ACTION
        && event->button() == Qt::LeftButton
        && !_yscale_badge_rect.isEmpty()
        && _yscale_badge_rect.contains(event->pos())) {
        _yscale_badge_pressed = true;
        reset_yscale();
        return;
    }

    // cancel potential ongoing MOVE action so click/drag is evaluated anew
    if (_action_type == LOGIC_MOVE) {
        set_action(NO_ACTION);
    }

    if (_action_type == NO_ACTION
        && event->button() == Qt::RightButton
        && _view.session().is_stopped_status())
    {
        if (_view.session().get_device()->get_work_mode() == LOGIC) {
            set_action(LOGIC_ZOOM);
        }
        else if (_view.session().get_device()->get_work_mode() == DSO) {
            if (_hover_hit) {
                const int64_t index = _view.pixel2index(event->pos().x());
                _view.add_cursor(index);
                _view.show_cursors(true);
            }
        }
    }

    if (_action_type == NO_ACTION &&
        event->button() == Qt::LeftButton &&
        _view.session().get_device()->get_work_mode() == DSO) {

       for(auto s : _view.session().get_signals())
       {
            if (s->signal_type() == SR_CHANNEL_DSO && s->enabled()) {
                DsoSignal *dsoSig = (DsoSignal*)s;
                if (dsoSig->get_trig_rect(0, _view.get_view_width()).contains(_mouse_point)) {
                   _drag_sig = s;
                   set_action(DSO_TRIG_MOVE);
                   dsoSig->select(true);
                   break;
                }
            }
        }
    }

    if (_action_type == NO_ACTION
            && event->button() == Qt::LeftButton) {
        if (_action_type == NO_ACTION && _view.search_cursor_shown()) {
            const int64_t searchX = _view.index2pixel(_view.get_search_cursor()->index());

            if (_view.get_search_cursor()->grabbed()) {
                _view.get_ruler()->rel_grabbed_cursor();
            }
            else if (qAbs(searchX - event->pos().x()) <= HitCursorMargin) {
                _view.get_ruler()->set_grabbed_cursor(_view.get_search_cursor());
                set_action(CURS_MOVE);
            }
        }

        if (_action_type == NO_ACTION && _view.cursors_shown()) {
            auto &cursor_list = _view.get_cursorList();
            auto i = cursor_list.begin();

            while (i != cursor_list.end()) {
                const int64_t cursorX = _view.index2pixel((*i)->index());
                if ((*i)->grabbed()) {
                    _view.get_ruler()->rel_grabbed_cursor();
                }
                else if (qAbs(cursorX - event->pos().x()) <= HitCursorMargin) {
                    _view.get_ruler()->set_grabbed_cursor(*i);
                    set_action(CURS_MOVE);
                    break;
                }
                i++;
            }
        }

        if (_action_type == NO_ACTION && _view.xcursors_shown()) {
            auto &xcursor_list = _view.get_xcursorList();
            auto i = xcursor_list.begin();
            const QRect xrect = _view.get_view_rect();

            while (i != xcursor_list.end()) {
                const double cursorX  = xrect.left() + (*i)->value(XCursor::XCur_Y)*xrect.width();
                const double cursorY0 = xrect.top() + (*i)->value(XCursor::XCur_X0)*xrect.height();
                const double cursorY1 = xrect.top() + (*i)->value(XCursor::XCur_X1)*xrect.height();

                if ((*i)->get_close_rect(xrect).contains(_view.hover_point())) {
                    _view.del_xcursor(*i);
                    if (xcursor_list.empty())
                        _view.show_xcursors(false);
                    break;
                }
                else if ((*i)->get_map_rect(xrect).contains(_view.hover_point())) {
                    auto &sigs = _view.session().get_signals();
                    auto s = sigs.begin();
                    bool sig_looped = ((*i)->channel() == NULL);
                    bool no_dsoSig = true;

                    while (true) {
                        if ((*s)->signal_type() == SR_CHANNEL_DSO && (*s)->enabled()) {
                            view::DsoSignal *dsoSig = (view::DsoSignal*)(*s);
                            no_dsoSig = false;
                            if (sig_looped) {
                                (*i)->set_channel(dsoSig);
                                break;
                            } else if (dsoSig == (*i)->channel()) {
                                sig_looped = true;
                            }
                        }

                        s++;
                        if (s == sigs.end()) {
                            if (no_dsoSig) {
                                (*i)->set_channel(NULL);
                                break;
                            }
                            sig_looped = true;
                            s = sigs.begin();
                        }
                    }
                    break;
                }
                else if ((*i)->grabbed() != XCursor::XCur_None) {
                    (*i)->set_grabbed((*i)->grabbed(), false);
                }
                else if (qAbs(cursorX - _view.hover_point().x()) <= HitCursorMargin &&
                           _view.hover_point().y() > min(cursorY0, cursorY1) &&
                           _view.hover_point().y() < max(cursorY0, cursorY1)) {
                    (*i)->set_grabbed(XCursor::XCur_Y, true);
                    set_action(CURS_MOVE);
                    break;
                }
                else if (qAbs(cursorY0 - _view.hover_point().y()) <= HitCursorMargin) {
                    (*i)->set_grabbed(XCursor::XCur_X0, true);
                    set_action(CURS_MOVE);
                    break;
                }
                else if (qAbs(cursorY1 - _view.hover_point().y()) <= HitCursorMargin) {
                    (*i)->set_grabbed(XCursor::XCur_X1, true);
                    set_action(CURS_MOVE);
                    break;
                }
                i++;
            }
        }
    }
}

void Viewport::updateDragVelocity(QMouseEvent *event)
{
    _drag_delta_t += _elapsed_time.elapsed();
    _elapsed_time.restart();
    _drag_delta_x += (_drag_last_mouse_pos - event->pos()).x();
    _drag_last_mouse_pos = event->pos();
// printf("elapsed=%lld delta_x=%d \n", _drag_delta_t, _drag_delta_x);
    if(_drag_delta_t > DragVelocityMeasureIntervalMs) {
        _drag_velocity = (double)_drag_delta_x / (double)_drag_delta_t;
        _drag_strength = _drag_velocity * 12; // adjust strength
// printf("_drag_velocity=%f _drag_strength=%d elapsed=%lld\n", _drag_velocity, _drag_strength, _drag_delta_t);
        _drag_delta_t = 0;
        _drag_delta_x = 0;
    }
}

void Viewport:: mouseMoveEvent(QMouseEvent *event)
{
	assert(event);
    _hover_hit = false;
    int mode = _view.session().get_device()->get_work_mode();

    if (event->buttons() & Qt::LeftButton) {
        if (_type == TIME_VIEW) {
            if (_action_type == NO_ACTION) {
                int64_t x = _mouse_down_offset.x() + (_mouse_down_point - event->pos()).x();
                _view.set_scale_offset(_view.scale(), x);
            }
            updateDragVelocity(event);
        }
        else if (_type == FFT_VIEW) {
            for(auto t: _view.session().get_spectrum_traces()) {
                if(t->enabled()) {
                    double delta = (_mouse_point - event->pos()).x();
                    t->set_offset(delta);
                    break;
                }
            }
        }
    }

    if (event->buttons() & Qt::MiddleButton) {
        if (_action_type == NO_ACTION) {
            _view.verticalScrollBar()->setValue(_mouse_down_offset.y() + _mouse_down_point.y() - event->pos().y());
        }
    }

    if (_type == TIME_VIEW) {
        if ((event->buttons() & Qt::LeftButton) ||
            !(event->buttons() | Qt::NoButton)) {
            if (_action_type == DSO_TRIG_MOVE) {
                if (_drag_sig && _drag_sig->signal_type() == SR_CHANNEL_DSO) {
                    view::DsoSignal *dsoSig = (view::DsoSignal*)_drag_sig;
                    dsoSig->set_trig_vpos(event->pos().y());
                    _dso_trig_moved = true;
                }
            }

            if (_action_type == CURS_MOVE) {
                TimeMarker* grabbed_marker = _view.get_ruler()->get_grabbed_cursor();
                if (grabbed_marker) {
                    int curX = _view.hover_point().x();
                    uint64_t index0 = 0, index1 = 0, index2 = 0;
                    bool logic = false;

                   for(auto s : _view.session().get_signals()) {
                        if (mode == LOGIC && s->signal_type() == SR_CHANNEL_LOGIC) {
                            view::LogicSignal *logicSig = (view::LogicSignal*)s;
                            if (logicSig->measure(event->pos(), index0, index1, index2)) {
                                logic = true;
                                break;
                            }
                        }
                        if (mode == DSO && s->signal_type() == SR_CHANNEL_DSO) {
                            view::DsoSignal *dsoSig = (view::DsoSignal*)s;
                            curX = min(dsoSig->get_view_rect().right(), curX);

                            if (curX < dsoSig->get_view_rect().left()){
                                curX = dsoSig->get_view_rect().left();
                            }
                            break;
                        }
                    }

                    const double pos = _view.pixel2index(curX);
                    const double pos_delta = pos - (uint64_t)pos;
                    const double curP = _view.index2pixel(index0);
                    const double curN = _view.index2pixel(index1);

                    if (logic && (curX - curP < SnapMinSpace || curN - curX < SnapMinSpace)) {
                        if (curX - curP < curN - curX)
                            grabbed_marker->set_index(index0);
                        else
                            grabbed_marker->set_index(index1);
                    }
                    else if ( pos_delta < 0.5) {
                        grabbed_marker->set_index((uint64_t)floor(pos));
                    }
                    else {
                        grabbed_marker->set_index((uint64_t)ceil(pos));
                    }

                    if (grabbed_marker == _view.get_search_cursor()) {
                        _view.set_search_pos(grabbed_marker->index(), false);
                    }

                    _view.cursor_moving();
                    _curs_moved = true;
                }
                else {
                    if (_view.xcursors_shown()) {
                        auto &xcursor_list = _view.get_xcursorList();
                        const QRect xrect = _view.get_view_rect();

                        for (auto xc : xcursor_list) {
                            if (xc->grabbed() != XCursor::XCur_None) {
                                if (xc->grabbed() == XCursor::XCur_Y) {
                                    int hover_x = _view.hover_point().x();

                                    if (hover_x  < xrect.left()){
                                        hover_x = xrect.left();
                                    }
                                    if (hover_x > xrect.right()){
                                        hover_x = xrect.right();
                                    }

                                    double rate = (hover_x - xrect.left()) * 1.0 / xrect.width();
                                    xc->set_value(xc->grabbed(), min(rate, 1.0));
                                }
                                else {
                                    int msy = _view.hover_point().y();
                                    int body_y = _view.get_body_height();
                                    if (msy > body_y)
                                        msy = body_y;

                                    double rate = (msy - xrect.top()) * 1.0 / xrect.height();
                                    xc->set_value(xc->grabbed(), max(rate, 0.0));
                                }
                                _xcurs_moved = true;
                                break;
                            }
                        }
                    }
                }
            }
        }
        if (!(event->buttons() | Qt::NoButton)) {
            if (_action_type == DSO_XM_STEP1 || _action_type == DSO_XM_STEP2) {
                for(auto s : _view.session().get_signals()) {
                    if (!s->get_view_rect().contains(event->pos())) {
                        clear_dso_xm();
                    }
                    break;
                }
            }

            if (_action_type == DSO_YM)
                _dso_ym_end = event->pos().y();
        }
    }

    _mouse_point = event->pos();

    measure();

    update(UpdateEventType::UPDATE_EV_MS_MOVE);
}

void Viewport::set_action(ActionType action)
{
    if (_action_type == LOGIC_JUMP && action != LOGIC_JUMP)
    {
       // int bbb = 0;
      // assert(0);
    }
    _action_type = action;
}

void Viewport::onLogicMouseRelease(QMouseEvent *event)
{
    bool quickScroll = AppConfig::Instance().appOptions.quickScroll;

    switch (_action_type)
    {
        case NO_ACTION:
        {
            if (event->button() == Qt::LeftButton && _view.session().is_stopped_status()){
                //priority 1
                //swipe dragging
                if (quickScroll && _action_type == NO_ACTION) {
                    updateDragVelocity(event);
                    if(abs(_drag_strength) > MinorDragRateUp) {
                        if (abs(_drag_strength) < MinorDragOffsetUp) {
                            // small swipe, continue at same speed and decelerate
                            _drag_timer.start(DragTimerIntervalMs);
                            set_action(LOGIC_MOVE);
                        }
                        else {
                            // fast swipe, give extra boost for increased scroll distance
                            _drag_strength *= 5;
                            _drag_timer.start(DragTimerIntervalMs);
                            set_action(LOGIC_MOVE);
                        }
                    }
                }

                // priority 2
                if (_action_type == NO_ACTION) {
                    if (_mouse_down_point.x() == event->pos().x()) {
                        const auto &sigs = _view.session().get_signals();

                        for(auto s : sigs) {
                            if (s->signal_type() == SR_CHANNEL_LOGIC) {
                                view::LogicSignal *logicSig = (view::LogicSignal*)s;
                                if (logicSig->is_by_edge(event->pos(), _edge_start, 10)) {
                                    set_action(LOGIC_JUMP);
                                    _cur_preX = _view.index2pixel(_edge_start);
                                    _cur_preY = logicSig->get_y();
                                    _cur_preY_top = logicSig->get_y() - logicSig->get_totalHeight()/2 - 12;
                                    _cur_preY_bottom = logicSig->get_y() + logicSig->get_totalHeight()/2 + 2;
                                    _cur_aftX = _cur_preX;
                                    _cur_aftY = _cur_preY;

                                    static int times = 0;
                                    times++;
                                    dsv_info("click by edge %d", times);
                                    break;
                                }
                            }
                        }
                    }
                }

                // priority 3
                if (_action_type == NO_ACTION) {
                    if (_mouse_down_point.x() == event->pos().x()) {
                        const auto  &sigs = _view.session().get_signals();

                        for(auto s : sigs) {
                            if (abs(event->pos().y() - s->get_y()) < _view.get_signalHeight()) {
                                set_action(LOGIC_EDGE);
                                _edge_start = _view.pixel2index(event->pos().x());
                                measure();
                                break;
                            }
                        }
                    }
                }
            }
            break;
        }
        case LOGIC_EDGE:
        {
            set_action(NO_ACTION);
            _edge_rising = 0;
            _edge_falling = 0;
            break;
        }
        case LOGIC_JUMP:
        {
            set_action(NO_ACTION);
            _edge_rising = 0;
            _edge_falling = 0;
            _edge_hit = false;
            break;
        }
        case LOGIC_ZOOM:
        {
            // A drag of a pixel or two is a shaky right click, not a zoom
            // into a window that narrow. A right click on a cursor opens
            // its menu, on an annotation it offers to copy its text.
            const int ClickMaxDrag = 2;
            const bool click = abs(event->pos().x() - _mouse_down_point.x()) <= ClickMaxDrag;
            if (!click) {
                int64_t newOffset = _view.x_offset() + (min(event->pos().x(), _mouse_down_point.x()));
                const double newScale = max(min(_view.scale() * abs(event->pos().x() - _mouse_down_point.x()) / _view.get_view_width(),
                                                _view.get_maxscale()), _view.get_minscale());
                newOffset = floor(newOffset * (_view.scale() / newScale));
                if (newScale != _view.scale())
                    _view.set_scale_offset(newScale, newOffset);
            }
            set_action(NO_ACTION);
            if (click && event->button() == Qt::RightButton) {
                if (!show_cursor_menu_at(event->pos()))
                    show_annotation_menu(event->pos());
            }
            break;
        }
        case LOGIC_MOVE:
        default:
            break;
    }
}

bool Viewport::show_cursor_menu_at(const QPoint &pos)
{
    if (!_view.cursors_shown())
        return false;

    // The nearest cursor line within reach.
    Cursor *near = NULL;
    int64_t best = HitCursorMargin + 1;

    for (auto c : _view.get_cursorList()) {
        const int64_t d = qAbs((int64_t)_view.index2pixel(c->index()) - pos.x());
        if (d < best) {
            best = d;
            near = c;
        }
    }

    if (near == NULL)
        return false;

    _view.show_cursor_menu(near, QCursor::pos());
    return true;
}

void Viewport::onDsoMouseRelease(QMouseEvent *event)
{
    switch (_action_type)
    {
        case NO_ACTION:
        {
            if (event->button() == Qt::LeftButton && _hover_hit)
            {
                set_action(DSO_YM);
                _dso_ym_valid = true;
                _dso_ym_sig_index = _hover_sig_index;
                _dso_ym_sig_value = _hover_sig_value;
                _dso_ym_index = _hover_index;
                _dso_ym_start = event->pos().y();
            }
            break;
        }
        case DSO_YM:
        {
            if (event->button() == Qt::LeftButton) {
                _dso_ym_end = event->pos().y();
                set_action(NO_ACTION);
            }
            else if (event->button() == Qt::RightButton) {
                set_action(NO_ACTION);
                _dso_ym_valid = false;
            }
            break;
        }
        case DSO_TRIG_MOVE:
        {
            if (_dso_trig_moved && event->button() == Qt::LeftButton) {
                _drag_sig = NULL;
                set_action(NO_ACTION);
                _dso_trig_moved = false;

                std::vector<Trace*> traces;
                _view.get_traces(ALL_VIEW, traces);

                for(auto t : traces){
                     t->select(false);
                }
            }
            break;
        }
        case DSO_XM_STEP0:
        {
            if (event->button() == Qt::LeftButton) {
                set_action(DSO_XM_STEP1);
                _dso_xm_valid = true;
            }
            break;
        }
        case DSO_XM_STEP1:
        {
            if (event->button() == Qt::LeftButton) {
                _dso_xm_index[1] = _view.pixel2index(event->pos().x());
                const uint64_t max_index = max(_dso_xm_index[0], _dso_xm_index[1]);
                _dso_xm_index[0] = min(_dso_xm_index[0], _dso_xm_index[1]);
                _dso_xm_index[1] = max_index;

                set_action(DSO_XM_STEP2);
            }
            else if (event->button() == Qt::RightButton) {
                clear_dso_xm();
                measure_updated();
            }
            break;
        }
        case DSO_XM_STEP2:
        {
            if (event->button() == Qt::LeftButton) {
                _dso_xm_index[2] = _view.pixel2index(event->pos().x());
                uint64_t max_index = max(_dso_xm_index[1], _dso_xm_index[2]);
                _dso_xm_index[1] = min(_dso_xm_index[1], _dso_xm_index[2]);
                _dso_xm_index[2] = max_index;

                max_index = max(_dso_xm_index[0], _dso_xm_index[1]);
                _dso_xm_index[0] = min(_dso_xm_index[0], _dso_xm_index[1]);
                _dso_xm_index[1] = max_index;

                set_action(NO_ACTION);
            }
            else if (event->button() == Qt::RightButton) {
                clear_dso_xm();
                measure_updated();
            }
            break;
        }
        default:
            break;
    }
}

void Viewport::onAnalogMouseRelease(QMouseEvent *event)
{
    (void)event;
}

void Viewport::mouseReleaseEvent(QMouseEvent *event)
{
    assert(event);

    // The press was consumed by the y-scale badge; ignore this release so it
    // is not also interpreted as a click on the trace below the badge.
    if (_yscale_badge_pressed) {
        _yscale_badge_pressed = false;
        return;
    }

    if (_type != TIME_VIEW){
        update(UpdateEventType::UPDATE_EV_MS_UP);
        return;
    }

    // A middle-button drag scrolls vertically (see mouseMoveEvent); land on
    // a channel once it ends, as a scroll bar drag does.
    if (event->button() == Qt::MiddleButton)
        _view.snap_v_scroll();

    int mode = _view.session().get_device()->get_work_mode();

    if (mode == LOGIC){
        onLogicMouseRelease(event);
    }
    else if (mode == DSO){
        onDsoMouseRelease(event);
    }
    else if (mode == ANALOG){
        onAnalogMouseRelease(event);
    }

    if (_action_type == CURS_MOVE) {
        if (_curs_moved && event->button() == Qt::LeftButton) {
            set_action(NO_ACTION);
            _view.get_ruler()->rel_grabbed_cursor();
            _view.cursor_moved();
            _curs_moved = false;
        }
        if (_xcurs_moved && event->button() == Qt::LeftButton) {
            set_action(NO_ACTION);
            auto &xcursor_list = _view.get_xcursorList();
            auto i = xcursor_list.begin();

            while (i != xcursor_list.end()) {
                (*i)->rel_grabbed();
                i++;
            }

            _xcurs_moved = false;
        }
    }

    /*
    // This code block prevents the cursor from moving.
    if (mode == LOGIC && event->button() == Qt::LeftButton){
        int clickX = _mouse_down_point.x();
        const int64_t index = _view.pixel2index(clickX);
        const int64_t total = _view.session().get_ring_sample_count();
        if (index > total){
            _measure_type = MeasureType::NO_MEASURE;
            set_action(NO_ACTION);
        }
    }
    */

    update(UpdateEventType::UPDATE_EV_MS_UP);
}

void Viewport::mouseDoubleClickEvent(QMouseEvent *event)
{
    assert (event);

    if (!_view.get_view_rect().contains(event->pos()))
        return;

    int mode = _view.session().get_device()->get_work_mode();

    if (mode == LOGIC)
    {
        if (event->button() == Qt::RightButton) {
            if (_view.scale() == _view.get_maxscale())
                _view.set_preScale_preOffset();
            else
                _view.set_scale_offset(_view.get_maxscale(), _view.get_min_offset());
        }
        else if (event->button() == Qt::LeftButton) {
            bool logic = false;
            uint64_t index;
            uint64_t index0 = 0, index1 = 0, index2 = 0;

            if (mode == LOGIC) {
                for(auto s : _view.session().get_signals()) {
                    if (s->signal_type() == SR_CHANNEL_LOGIC) {
                        view::LogicSignal *logicSig  = (view::LogicSignal*)s;
                        if (logicSig->measure(event->pos(), index0, index1, index2)) {
                            logic = true;
                            break;
                        }
                    }
                }
            }
            const double curX = event->pos().x();
            const double curP = _view.index2pixel(index0);
            const double curN = _view.index2pixel(index1);

            if (logic && (curX - curP < SnapMinSpace || curN - curX < SnapMinSpace)) {
                if (curX - curP < curN - curX)
                    index = index0;
                else
                    index = index1;
            }
            else {
                index = _view.pixel2index(curX);
            }

            _view.add_cursor(index);
            _view.show_cursors(true);
        }

        update(UpdateEventType::UPDATE_EV_MS_CLICK);
    }
    else if (_view.session().get_device()->get_work_mode() == DSO
             && _view.session().is_init_status() == false
             && event->button() == Qt::LeftButton) {
        if (_dso_xm_valid) {
            clear_dso_xm();
            measure_updated();
        }
        else if (_action_type == NO_ACTION) {
            for(auto s : _view.session().get_signals()) {
                if (s->get_view_rect().contains(event->pos())) {
                    _dso_xm_index[0] = _view.pixel2index(event->pos().x());
                    _dso_xm_y = event->pos().y();
                    set_action(DSO_XM_STEP0);
                }
                break;
            }
        }
    }
    else if (_view.session().get_device()->get_work_mode() == ANALOG) {
        if (event->button() == Qt::LeftButton) {
            uint64_t index;
            const double curX = event->pos().x();
            index = _view.pixel2index(curX);
            _view.add_cursor(index);
            _view.show_cursors(true);
        }
    }
}

void Viewport::wheelEvent(QWheelEvent *event)
{
    assert(event);

    if (_view.header_is_draging()){
        return;
    }

    int x = 0;  //mouse x pos
    int delta = 0;
    bool isVertical = true;

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    x = (int)event->position().x();
    int anglex = event->angleDelta().x();
    int angley = event->angleDelta().y();

    if (anglex == 0 || ABS_VAL(angley) >= ABS_VAL(anglex)){
        delta = angley;
        isVertical = true;
    }
    else{
        delta = anglex;
        isVertical = false; //hori direction
    }
#else
    x = event->x();
    delta = event->delta();
    isVertical = event->orientation() == Qt::Vertical;
#endif

    bool verticalScrollIsZoom = AppConfig::Instance().appOptions.verticalScrollIsZoom;
    bool doVScroll = false;
    if (isVertical) {
        if(verticalScrollIsZoom) {
            doVScroll = event->modifiers() & Qt::ControlModifier;
        } else {
            doVScroll = !(event->modifiers() & Qt::ControlModifier);
        }
    }
    double zoom_scale = (double)delta / 120.0;

    if(event->inverted()) {
        zoom_scale = -zoom_scale;
    }

    if (_type == FFT_VIEW)
    {
        for (auto t : _view.session().get_spectrum_traces())
        {
            if (t->enabled())
            {
                t->zoom(zoom_scale, x);
                break;
            }
        }
    }
    else if (_type == TIME_VIEW)
    {
        static bool bLstTime = false;

        if (isVertical)
        {
            const bool vZoom = (event->modifiers() & Qt::ControlModifier) &&
                               (event->modifiers() & Qt::ShiftModifier);

            if (vZoom) {
                // Ctrl+Shift+wheel: scale the trace height in the y axis so
                // signals can use the full window height.
                _view.vzoom(zoom_scale);
                flash_yscale_badge();
            }
            // Vertical scrolling is interpreted as zooming in/out
            else if(doVScroll) {
                _view.scroll_v_by_wheel(delta);
            } else {
                _view.zoom(zoom_scale, x);
            }
        }
        else
        {
            bLstTime = false;
            (void)bLstTime;

            // Horizontal scrolling is interpreted as moving left/right
            if (!(event->modifiers() & Qt::ShiftModifier))
                _view.set_scale_offset(_view.scale(), _view.x_offset() - delta);
        }
    }

    const auto &sigs = _view.session().get_signals();
    for (auto s : sigs)
    {
        if (s->signal_type() == SR_CHANNEL_DSO){
            view::DsoSignal *dsoSig = (view::DsoSignal*)s;
            dsoSig->auto_end();
        }
    }

    measure();
}

bool Viewport::gestureEvent(QNativeGestureEvent *event)
{
    static double total_scale = 0;
    switch(event->gestureType()) {
        case Qt::BeginNativeGesture:
            break;
        case Qt::EndNativeGesture:
            total_scale = 0;
            break;
        case Qt::ZoomNativeGesture: {
            total_scale += event->value() * 2;
            if (_view.zoom(total_scale, _view.hover_point().x()))
                total_scale = 0;
            }
            break;
        case Qt::SmartZoomNativeGesture:
            _view.zoom(-1, _view.hover_point().x());
            break;
        default:
            return QWidget::event(event);
    }

    measure();
    return true;
}

void Viewport::leaveEvent(QEvent *)
{
    _mouse_point = QPoint(-1, -1);

    if (_action_type == LOGIC_EDGE) {
        _edge_rising = 0;
        _edge_falling = 0;
        set_action(NO_ACTION);
    }
    else if (_action_type == LOGIC_JUMP) {
        _edge_rising = 0;
        _edge_falling = 0;
        set_action(NO_ACTION);
    }
    else if (_action_type == LOGIC_MOVE) {
        // continue swipe scrolling even when mouse leaves viewport
    }
    else if (_action_type == DSO_XM_STEP1 || _action_type == DSO_XM_STEP2) {
        clear_dso_xm();
    }
    else if (_action_type == DSO_YM) {
        _dso_ym_valid = false;
        set_action(NO_ACTION);
    }

    clear_measure();
}

void Viewport::resizeEvent(QResizeEvent*)
{

}

void Viewport::set_receive_len(quint64 length)
{
    if (length == 0) {
        _sample_received = 0;
        start_trigger_timer(333);
        _tigger_wait_times = 0;
        _is_checked_trig = false;
    }
    else {
        stop_trigger_timer();

        if (_sample_received + length > _view.session().cur_samplelimits())
            _sample_received = _view.session().cur_samplelimits();
        else
            _sample_received += length;
    }

    int mode = _view.session().get_device()->get_work_mode();

    if (mode == LOGIC)
    {
        if (_view.session().get_device()->is_file() == false)
        {
            if (!_is_checked_trig && _view.session().is_triged()){
                _view.get_viewstatus()->set_trig_time(_view.session().get_trig_time());
                _view.get_viewstatus()->update();
                _is_checked_trig = true;
            }
        }

        if (_view.session().is_repeat_mode())
        {
            double progress = 0;
            int progress100 = 0;
            get_captured_progress(progress, progress100);
            _view.show_captured_progress(_transfer_started, progress100);

            if (_view.session().is_single_buffer()){
                if (_view.session().have_new_realtime_refresh(true) == false){
                    return;
                }
            }
            else{
                return;
            }
        }
        else if (_view.session().is_realtime_refresh())
        {
            if (_view.session().have_new_realtime_refresh(true) == false){
                return;
            }
        }
    }

    if (mode == LOGIC && AppConfig::Instance().appOptions.autoScrollLatestData
        && _view.session().is_realtime_refresh())
    {
        _view.scroll_to_logic_last_data_time();
    }

    // Received new data, and refresh the view.
    update(UpdateEventType::UPDATE_EV_GENERIC);
}

void Viewport::update(int event)
{
    (void)event;
    QWidget::update();
}

void Viewport::clear_measure()
{
    _measure_type = NO_MEASURE;
    update(UpdateEventType::UPDATE_EV_GENERIC);
}

void Viewport::clear_dso_xm()
{
    _dso_xm_valid = false;
    _mm_width_time = View::Unknown_Str;
    _mm_width_samples = View::Unknown_Str;
    _mm_period_time = View::Unknown_Str;
    _mm_period_samples = View::Unknown_Str;
    _mm_freq = View::Unknown_Str;
    _mm_duty = View::Unknown_Str;

    set_action(NO_ACTION);
}

void Viewport::measure()
{
    if (_view.session().is_data_lock())
        return;
    if (_view.session().is_loop_mode() && _view.session().is_working())
        return;

    _measure_type = NO_MEASURE;

    if (_type == TIME_VIEW) {
        const uint64_t sample_rate = _view.session().cur_snap_samplerate();

        for(auto s : _view.session().get_signals()) {
            if (s->signal_type() == SR_CHANNEL_LOGIC) {
                view::LogicSignal *logicSig  = (view::LogicSignal*)s;
                bool edge0;
                if (_action_type == NO_ACTION) {
                    if (logicSig->measure(_mouse_point, _cur_sample, _nxt_sample, _thd_sample, edge0)) {
                        _measure_type = LOGIC_FREQ;

                        _mm_width_time = _view.get_ruler()->format_real_time(_nxt_sample - _cur_sample, sample_rate);
                        _mm_width_samples = _view.get_ruler()->format_samples(_nxt_sample - _cur_sample);
                        _mm_period_time = _thd_sample != 0 ? _view.get_ruler()->format_real_time(_thd_sample - _cur_sample, sample_rate) : View::Unknown_Str;
                        _mm_period_samples = _thd_sample != 0 ? _view.get_ruler()->format_samples(_thd_sample - _cur_sample) : View::Unknown_Str;
                        _mm_freq = _thd_sample != 0 ? _view.get_ruler()->format_real_freq(_thd_sample - _cur_sample, sample_rate) : View::Unknown_Str;
                        _cur_preX = _view.index2pixel(_cur_sample);
                        _cur_aftX = _view.index2pixel(_nxt_sample);
                        _cur_thdX = _view.index2pixel(_thd_sample);
                        _cur_midY = logicSig->get_y();
                        _cur_trace = logicSig;
                        _cur_preEdge = edge0;
                        if(_thd_sample != 0) {
                            uint64_t duty_pos = edge0 ? _nxt_sample - _cur_sample : _thd_sample  - _nxt_sample;
                            double duty_pct_pos = duty_pos * 100.0 / (_thd_sample - _cur_sample);
                            double duty_pct_neg = 100.0 - duty_pct_pos;
                            _mm_duty = "+"+QString::number(duty_pct_pos, 'f', 2) + "% / "
                                     + "-" +QString::number(duty_pct_neg, 'f', 2) + "%";
                        } else {
                            _mm_duty = View::Unknown_Str;
                        }
                        break;
                    }
                    else {
                        _measure_type = NO_MEASURE;
                        _mm_width_time = View::Unknown_Str;
                        _mm_width_samples = View::Unknown_Str;
                        _mm_period_time = View::Unknown_Str;
                        _mm_period_samples = View::Unknown_Str;
                        _mm_freq = View::Unknown_Str;
                        _mm_duty = View::Unknown_Str;
                    }
                }
                else if (_action_type == LOGIC_EDGE) {
                    QPoint edge_point(_view.hover_point().x(), _mouse_down_point.y());
                    if (logicSig->edges(edge_point, _edge_start, _edge_rising, _edge_falling)) {
                        _cur_preX = _view.index2pixel(_edge_start);
                        _cur_aftX = _view.hover_point().x();
                        _cur_midY = logicSig->get_y();

                        _em_rising = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_RISING), "Rising: ") + QString::number(_edge_rising);
                        _em_falling = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_FALLING), "Falling: ") + QString::number(_edge_falling);
                        _em_edges = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_Edges_1), "Edges: ") + QString::number(_edge_rising + _edge_falling);

                        break;
                    }
                }
                else if (_action_type == LOGIC_JUMP) {
                    if (logicSig->edge(_view.hover_point(), _edge_end, 10)) {
                        _cur_aftX = _view.index2pixel(_edge_end);
                        _cur_aftY = logicSig->get_y();
                        _edge_hit = true;
                        break;
                    }
                    else {
                        _cur_preX = _view.index2pixel(_edge_start);
                        _cur_aftX = _view.hover_point().x();
                        _cur_aftY = _view.hover_point().y();
                        _edge_end = _view.pixel2index(_cur_aftX);
                        _edge_hit = false;
                    }
                }
            }
            else if (s->signal_type() == SR_CHANNEL_DSO) {
                 view::DsoSignal *dsoSig = ( view::DsoSignal*)s;
                // measure() must run even while the channel is disabled: it
                // resets its own hover state (_hover_en = false) and returns
                // false in that case. Gating the call itself on s->enabled()
                // (as before) skipped that reset entirely, so a channel
                // disabled after being hovered kept showing a stale row in
                // the floating measurement panel forever.
                //
                // Only ever promote _measure_type to DSO_VALUE here, never
                // reset it back to NO_MEASURE - it already starts each call
                // at NO_MEASURE (set once above, before this loop), and with
                // several DSO/analog channels in play, one channel failing
                // to hover-match (e.g. because it's disabled, or the mouse
                // is outside its row in split mode) must not clobber another
                // channel's successful match from earlier in this same loop.
                if (_measure_en && dsoSig->measure(_view.hover_point())) {
                    _measure_type = DSO_VALUE;
                }
            }
            else if (s->signal_type() == SR_CHANNEL_ANALOG) {
                view::AnalogSignal *analogSig = (view::AnalogSignal*)s;
                if (_measure_en && analogSig->measure(_view.hover_point())) {
                    _measure_type = DSO_VALUE;
                }
            }
        }
        const auto mathTrace = _view.session().get_math_trace();
        if (mathTrace && mathTrace->enabled()) {
            if (_measure_en && mathTrace->measure(_view.hover_point())) {
                _measure_type = DSO_VALUE;
            } else {
                _measure_type = NO_MEASURE;
            }
        }

        if (_action_type == NO_ACTION && _measure_type == NO_MEASURE) {
            for (auto t : _view.session().get_decode_signals()) {
                if (t->annotation_at(_mouse_point, _ann_hover)) {
                    _measure_type = DECODE_ANN;
                    break;
                }
            }
        }
    }
    else if (_type == FFT_VIEW) {
        for(auto t : _view.session().get_spectrum_traces()) {
            if(t->enabled()) {
                t->measure(_mouse_point);
            }
        }
    }

    measure_updated();
}

void Viewport::paintMeasure(QPainter &p, QColor fore, QColor back)
{
    const int line_width = 1;
    const int arrowhead_length = 2;
    QColor active_color = back.black() > 0x80 ? View::Orange : View::Purple;
    QColor active_color2 = back.black() > 0x80 ? Qt::yellow : Qt::darkRed;
    QColor rising_edge_color = View::TransparentLightRed;
    QColor falling_edge_color = View::TransparentLightBlue;

    _hover_hit = false;

    int hoverpoint_x = _view.hover_point().x();
    int hoverpoint_y = _view.hover_point().y();

    QColor hover_color = fore;
    hover_color.setAlpha(140);
    p.setPen(QPen(hover_color, 1, Qt::DashLine));
    p.drawLine(QLineF(hoverpoint_x, 0, hoverpoint_x, _view.get_view_height()));

    if (_action_type == NO_ACTION &&
        _measure_type == LOGIC_FREQ) {
        int widthY = _cur_midY - 4;
        int periodY = _cur_midY + 4;

        int xoffset = line_width / 2;
        int width_X1, width_X2, width_arrowhead_offset;
        int period_X1, period_X2, period_arrowhead_offset;

        int edge_topY = _cur_midY - _cur_trace->get_totalHeight()/2;
        int edge_bottomY = _cur_midY + _cur_trace->get_totalHeight()/2;

        // for small spaces between two edges, draw arrowheads outside
        if((_cur_aftX - _cur_preX) < (3 * arrowhead_length + line_width)) {
            width_X1 = _cur_preX - xoffset;
            width_X2 = _cur_aftX + xoffset;
            width_arrowhead_offset = -arrowhead_length;
        } else {
            width_X1 = _cur_preX + xoffset;
            width_X2 = _cur_aftX - xoffset;
            width_arrowhead_offset = arrowhead_length;
        }
        if((_cur_thdX - _cur_preX) < (3 * arrowhead_length + line_width)) {
            period_X1 = _cur_preX - xoffset;
            period_X2 = _cur_thdX + xoffset;
            period_arrowhead_offset = -arrowhead_length;
        } else {
            period_X1 = _cur_preX + xoffset;
            period_X2 = _cur_thdX - xoffset;
            period_arrowhead_offset = arrowhead_length;
        }

        p.setPen(QPen(active_color, line_width));
        p.drawLine(QLineF(width_X1, widthY, width_X2, widthY));
        p.drawLine(QLineF(width_X1, widthY, width_X1 + width_arrowhead_offset, widthY - width_arrowhead_offset));
        p.drawLine(QLineF(width_X1, widthY, width_X1 + width_arrowhead_offset, widthY + width_arrowhead_offset));
        p.drawLine(QLineF(width_X2 - width_arrowhead_offset, widthY - width_arrowhead_offset, width_X2, widthY));
        p.drawLine(QLineF(width_X2 - width_arrowhead_offset, widthY + width_arrowhead_offset, width_X2, widthY));

        p.setPen(QPen(_cur_preEdge ? rising_edge_color : falling_edge_color, 1, Qt::DashLine));
        p.drawLine(QLineF(_cur_preX, 0, _cur_preX, _view.get_view_height()));
        p.setPen(QPen(active_color2, 1));
        p.drawLine(QLineF(_cur_preX, edge_topY, _cur_preX, edge_bottomY));

        p.setPen(QPen(_cur_preEdge ? falling_edge_color : rising_edge_color, 1, Qt::DashLine));
        p.drawLine(QLineF(_cur_aftX, 0, _cur_aftX, _view.get_view_height()));
        p.setPen(QPen(active_color, 1));
        p.drawLine(QLineF(_cur_aftX, edge_topY, _cur_aftX, edge_bottomY));

        if (_thd_sample != 0) {
            p.setPen(QPen(active_color2, line_width));
            p.drawLine(QLineF(period_X1, periodY, period_X2, periodY));
            p.drawLine(QLineF(period_X1, periodY, period_X1 + period_arrowhead_offset, periodY - period_arrowhead_offset));
            p.drawLine(QLineF(period_X1, periodY, period_X1 + period_arrowhead_offset, periodY + period_arrowhead_offset));
            p.drawLine(QLineF(period_X2 - period_arrowhead_offset, periodY - period_arrowhead_offset, period_X2, periodY));
            p.drawLine(QLineF(period_X2 - period_arrowhead_offset, periodY + period_arrowhead_offset, period_X2, periodY));
            p.setPen(QPen(_cur_preEdge ? rising_edge_color : falling_edge_color, 1, Qt::DashLine));
            p.drawLine(QLineF(_cur_thdX, 0, _cur_thdX, _view.get_view_height()));
            p.setPen(QPen(active_color2, 1));
            p.drawLine(QLineF(_cur_thdX, edge_topY, _cur_thdX, edge_bottomY));
        }

        if (_measure_en) {
            // Scale the hover info popup together with the traces/text.
            const double sc = _view.get_trace_font_scale();

            // Use an explicit (scaled, non-condensed) font so the popup text
            // and its box stay consistent regardless of prior painter state.
            QFont measure_font = p.font();
            measure_font.setStretch(QFont::Unstretched);
            float mfSize = AppConfig::Instance().GetTraceFontSize();
            measure_font.setPointSizeF(mfSize * sc);
            p.setFont(measure_font);

            int typical_width = p.boundingRect(0, 0, INT_MAX, INT_MAX,
                Qt::AlignLeft | Qt::AlignTop, _mm_width_time).width();
            typical_width = max(typical_width, p.boundingRect(0, 0, INT_MAX, INT_MAX,
                Qt::AlignLeft | Qt::AlignTop, _mm_period_time).width());
            typical_width = max(typical_width, p.boundingRect(0, 0, INT_MAX, INT_MAX,
                Qt::AlignLeft | Qt::AlignTop, _mm_freq).width());
            typical_width = max(typical_width, p.boundingRect(0, 0, INT_MAX, INT_MAX,
                Qt::AlignLeft | Qt::AlignTop, _mm_duty).width());

            // Measure the (localized) row labels too - a flat padding guess
            // isn't enough once translations run longer than English (e.g.
            // German "Tastverhältnis: " for "Duty Cycle: "), which is what
            // caused the label and value text to overlap in the same row.
            const QString label_width_str = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_WIDTH), "Width: ");
            const QString label_period_str = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_PERIOD), "Period: ");
            const QString label_freq_str = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_FREQUENCY), "Frequency: ");
            const QString label_duty_str = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_DUTY_CYCLE), "Duty Cycle: ");
            int label_width = p.boundingRect(0, 0, INT_MAX, INT_MAX,
                Qt::AlignLeft | Qt::AlignTop, label_width_str).width();
            label_width = max(label_width, p.boundingRect(0, 0, INT_MAX, INT_MAX,
                Qt::AlignLeft | Qt::AlignTop, label_period_str).width());
            label_width = max(label_width, p.boundingRect(0, 0, INT_MAX, INT_MAX,
                Qt::AlignLeft | Qt::AlignTop, label_freq_str).width());
            label_width = max(label_width, p.boundingRect(0, 0, INT_MAX, INT_MAX,
                Qt::AlignLeft | Qt::AlignTop, label_duty_str).width());

            typical_width = typical_width + label_width + (int)(40 * sc);

            const QString mm_period_samples_long = _mm_period_samples + " " + L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SAMPLES), " samples");
            const QString mm_width_samples_long = _mm_width_samples + " " + L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SAMPLES), " samples");
            const double box_h = 140.0 * sc;
            const double pad = 5.0 * sc;
            const double row_h = 20.0 * sc;
            const double width = _view.get_view_width() - _view.verticalScrollBar()->geometry().width();
            // Drawn in viewport coordinates, so clamp against this widget's
            // own height less whatever the status bar covers. The old
            // View::StatusHeight constant is the LOGIC height - in DSO the
            // bar is 55px and the popup ended up behind it.
            const double height = this->height() - _view.get_status_overlap();
            const double left = hoverpoint_x;
            const double top = hoverpoint_y;
            const double right = left + typical_width;
            const double bottom = top + box_h;
            double hover_x, hover_y;
            if(right > width) {
                hover_x = left - typical_width - MouseEdgeClearance;
            } else {
                hover_x = left + MousePointerClearance;
            }
            if(bottom > height) {
                hover_y = top - box_h - MousePointerClearance;
                if(right <= width) {
                    hover_x = left + MouseEdgeClearance;
                }
            } else {
                hover_y = top + MousePointerClearance;
            }
            QPointF org_pos = QPointF(hover_x, hover_y);
            const double tw = (double)typical_width - 2 * pad;
            QRectF measure_rect  = QRectF(org_pos.x(), org_pos.y(), (double)typical_width, box_h);
            QRectF measure1_rect = QRectF(org_pos.x()+pad, org_pos.y()+pad,        tw, row_h);
            QRectF measure2_rect = QRectF(org_pos.x()+pad, org_pos.y()+25.0*sc,    tw, row_h);
            QRectF measure3_rect = QRectF(org_pos.x()+pad, org_pos.y()+50.0*sc,    tw, row_h);
            QRectF measure4_rect = QRectF(org_pos.x()+pad, org_pos.y()+70.0*sc,    tw, row_h);
            QRectF measure5_rect = QRectF(org_pos.x()+pad, org_pos.y()+95.0*sc,    tw, row_h);
            QRectF measure6_rect = QRectF(org_pos.x()+pad, org_pos.y()+115.0*sc,   tw, row_h);

            p.setPen(Qt::NoPen);
            p.setBrush(back.black() > 0x80 ? View::TransparentLightBlue : View::TransparentLightYellow);
            p.drawRect(measure_rect);

            p.setPen(active_color);
            p.drawText(measure1_rect, Qt::AlignLeft | Qt::AlignVCenter, label_width_str);
            p.drawText(measure1_rect, Qt::AlignRight | Qt::AlignVCenter,_mm_width_time);
            p.drawText(measure2_rect, Qt::AlignRight | Qt::AlignVCenter,mm_width_samples_long);
            p.setPen(active_color2);
            p.drawText(measure3_rect, Qt::AlignLeft | Qt::AlignVCenter, label_period_str);
            p.drawText(measure3_rect, Qt::AlignRight | Qt::AlignVCenter, _mm_period_time);
            p.drawText(measure4_rect, Qt::AlignRight | Qt::AlignVCenter, mm_period_samples_long);
            p.setPen(active_color);
            p.drawText(measure5_rect, Qt::AlignLeft | Qt::AlignVCenter, label_freq_str);
            p.drawText(measure5_rect, Qt::AlignRight | Qt::AlignVCenter, _mm_freq);
            p.drawText(measure6_rect, Qt::AlignLeft | Qt::AlignVCenter, label_duty_str);
            p.drawText(measure6_rect, Qt::AlignRight | Qt::AlignVCenter, _mm_duty);
        }
    }

    if (_action_type == NO_ACTION &&
        _measure_type == DECODE_ANN) {
        paintAnnotationHover(p, fore, back);
    }

    if (_action_type == NO_ACTION &&
        _measure_type == DSO_VALUE) {

        struct MRow { QString name; QString val; QColor colour; };
        std::vector<MRow> rows;
        bool have_hover_index = false;
        uint64_t hover_sample_index = 0;
        // Channels whose row the mouse is over; their references get a row too.
        std::vector<int> hovered_channels;

        for(auto s : _view.session().get_signals()) {
            if (s->signal_type() == SR_CHANNEL_DSO) {
                uint64_t index;
                double value;
                view::DsoSignal *dsoSig  = (view::DsoSignal*)s;
                QPointF hpoint;
                if (dsoSig->get_hover(index, hpoint, value)) {
                    p.setPen(QPen(fore, 1, Qt::DashLine));
                    p.setBrush(Qt::NoBrush);
                    p.drawLine(hpoint.x(), dsoSig->get_view_rect().top(),
                               hpoint.x(), dsoSig->get_view_rect().bottom());

                    MRow r;
                    r.name = "CH" + dsoSig->get_name();
                    r.val = dsoSig->get_voltage(dsoSig->get_hw_offset() - value, 3);
                    r.colour = dsoSig->get_colour();
                    rows.push_back(r);
                    hovered_channels.push_back(dsoSig->get_index());

                    if (!have_hover_index) {
                        hover_sample_index = index;
                        have_hover_index = true;
                    }
                }
            }
            else if (s->signal_type() == SR_CHANNEL_ANALOG) {
                uint64_t index;
                double value;
                QPointF hpoint;
                view::AnalogSignal* analogSig = (view::AnalogSignal*)s;
                if (analogSig->get_hover(index, hpoint, value)) {
                    p.setPen(QPen(fore, 1, Qt::DashLine));
                    p.setBrush(Qt::NoBrush);
                    p.drawLine(hpoint.x(), analogSig->get_view_rect().top(),
                               hpoint.x(), analogSig->get_view_rect().bottom());
                }
            }
        }

        // Saved reference waveforms of the hovered channels. The sample under
        // the mouse is found by inverting paint_ref_waves()' x mapping, and the
        // code converted with the reference's own capture-time calibration.
        const double vscale = _view.scale();
        if (!hovered_channels.empty() && vscale > 0) {
            for (auto &rw : _view.session().get_ref_waves()) {
                if (std::find(hovered_channels.begin(), hovered_channels.end(),
                              rw.index) == hovered_channels.end())
                    continue;
                if (rw.samples.empty() || rw.samplerate <= 0)
                    continue;

                const double samples_per_pixel = rw.samplerate * vscale;
                const double s = (hoverpoint_x + _view.x_offset()) * samples_per_pixel
                                 - _view.trig_hoff();
                const int64_t idx = (int64_t)floor(s + 0.5);
                if (idx < 0 || idx >= (int64_t)rw.samples.size())
                    continue;

                const double mv = (rw.hw_offset - rw.samples[idx]) * rw.mv_per_code;
                MRow r;
                r.name = rw.name;
                r.val = fabs(mv) >= 1000 ? QString::number(mv / 1000.0, 'f', 3) + "V"
                                         : QString::number(mv, 'f', 3) + "mV";
                r.colour = rw.colour;
                rows.push_back(r);
            }
        }

        // Draw the hovered voltages in a single floating panel (like the
        // logic-mode measurement popup) instead of printing each number on
        // top of its trace, where it is hard to read.
        if (!rows.empty()) {
            if (have_hover_index) {
                MRow r;
                r.name = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TIME), "Time");
                r.val = _view.get_ruler()->format_real_time(
                    (int64_t)hover_sample_index - (int64_t)_view.time_origin(),
                    _view.session().cur_snap_samplerate(),
                    _view.time_from_trigger());
                r.colour = fore;
                rows.insert(rows.begin(), r);
            }

            // The floating panel is drawn 50% larger than the trace font and
            // in bold to keep the hovered values easy to read.
            const double sc = _view.get_trace_font_scale() * 1.2;
            QFont measure_font = p.font();
            measure_font.setStretch(QFont::Unstretched);
            measure_font.setBold(true);
            measure_font.setPointSizeF(AppConfig::Instance().GetTraceFontSize() * sc);
            p.setFont(measure_font);

            // Size the value column from a worst-case template rather than the
            // actual strings, so the panel doesn't resize when a value's unit
            // switches (e.g. V <-> mV) as the signal changes.
            const QString val_w_template = "-999.000mV";

            int name_w = 0, val_w = p.boundingRect(0, 0, INT_MAX, INT_MAX,
                Qt::AlignLeft | Qt::AlignVCenter, val_w_template).width();
            for (auto &r : rows) {
                name_w = max(name_w, p.boundingRect(0, 0, INT_MAX, INT_MAX,
                    Qt::AlignLeft | Qt::AlignVCenter, r.name).width());
                val_w = max(val_w, p.boundingRect(0, 0, INT_MAX, INT_MAX,
                    Qt::AlignLeft | Qt::AlignVCenter, r.val).width());
            }

            const double pad = 6.0 * sc;
            const double gap = 16.0 * sc;
            const double row_h = 20.0 * sc;
            const double box_w = pad * 2 + name_w + gap + val_w;
            const double box_h = pad * 2 + row_h * rows.size();

            const double width = _view.get_view_width()
                - _view.verticalScrollBar()->geometry().width();
            const double vheight = this->height() - _view.get_status_overlap();

            // Offset from the cursor, flipping to stay inside the view.
            double bx = hoverpoint_x + MousePointerClearance;
            double by = hoverpoint_y + MousePointerClearance;
            if (bx + box_w > width)   bx = hoverpoint_x - box_w - MouseEdgeClearance;
            if (by + box_h > vheight) by = hoverpoint_y - box_h - MousePointerClearance;
            if (bx < 0) bx = 0;
            if (by < 0) by = 0;

            p.setPen(Qt::NoPen);
            p.setBrush(back.black() > 0x80 ? View::TransparentLightBlue
                                           : View::TransparentLightYellow);
            p.drawRect(QRectF(bx, by, box_w, box_h));

            for (size_t i = 0; i < rows.size(); i++) {
                QRectF rr(bx + pad, by + pad + i * row_h, box_w - 2 * pad, row_h);
                p.setPen(rows[i].colour);
                p.drawText(rr, Qt::AlignLeft | Qt::AlignVCenter, rows[i].name);
                p.setPen(fore);
                p.drawText(rr, Qt::AlignRight | Qt::AlignVCenter, rows[i].val);
            }
        }
    }

    if (_dso_ym_valid) {
        for(auto s : _view.session().get_signals()) {
            if (s->signal_type() == SR_CHANNEL_DSO) {
                view::DsoSignal *dsoSig = (view::DsoSignal*)s;
                if (dsoSig->get_index() == _dso_ym_sig_index) {
                    p.setPen(QPen(dsoSig->get_colour(), 1, Qt::DotLine));
                    const int text_height = p.boundingRect(0, 0, INT_MAX, INT_MAX,
                        Qt::AlignLeft | Qt::AlignTop, "W").height();
                    const int64_t x = _view.index2pixel(_dso_ym_index);
                    p.drawLine(x-10, _dso_ym_start,
                               x+10, _dso_ym_start);
                    p.drawLine(x, _dso_ym_start,
                               x, _dso_ym_end);
                    p.drawLine(0, _dso_ym_end,
                               _view.get_view_width(), _dso_ym_end);

                    // -- vertical delta value
                    double hrate = (_dso_ym_start - _dso_ym_end) * 1.0f / _view.get_view_height();
                    double value = hrate  * dsoSig->get_vDialValue() * dsoSig->get_factor() * DS_CONF_DSO_VDIVS;
                    QString value_str = abs(value) > 1000 ? QString::number(value/1000.0, 'f', 2) + "V" : QString::number(value, 'f', 2) + "mV";
                    int value_rect_width = p.boundingRect(0, 0, INT_MAX, INT_MAX,
                                                      Qt::AlignLeft | Qt::AlignVCenter, value_str).width();
                    p.drawText(QRect(x+10, abs(_dso_ym_start+_dso_ym_end)/2, value_rect_width, text_height),
                               value_str);

                    // -- start value
                    value_str = abs(_dso_ym_sig_value) > 1000 ? QString::number(_dso_ym_sig_value/1000.0, 'f', 2) + "V" : QString::number(_dso_ym_sig_value, 'f', 2) + "mV";
                    value_rect_width = p.boundingRect(0, 0, INT_MAX, INT_MAX,
                                                      Qt::AlignLeft | Qt::AlignVCenter, value_str).width();
                    int str_y = value > 0 ? _dso_ym_start : _dso_ym_start - text_height;
                    p.drawText(QRect(x-0.5*value_rect_width, str_y, value_rect_width, text_height),
                               value_str);

                    // -- end value
                    double end_value = _dso_ym_sig_value + value;
                    value_str = abs(end_value) > 1000 ? QString::number(end_value/1000.0, 'f', 2) + "V" : QString::number(end_value, 'f', 2) + "mV";
                    value_rect_width = p.boundingRect(0, 0, INT_MAX, INT_MAX,
                                                      Qt::AlignLeft | Qt::AlignVCenter, value_str).width();
                    str_y = value > 0 ? _dso_ym_end-text_height : _dso_ym_end;
                    p.drawText(QRect(x-0.5*value_rect_width, str_y, value_rect_width, text_height),
                               value_str);
                    break;
                }
            }
        }
    }

    if (_dso_xm_valid) {
        p.setPen(QPen(Qt::red, 1, Qt::DotLine));
        int measure_line_count = 6;
        const int text_height = p.boundingRect(0, 0, INT_MAX, INT_MAX,
            Qt::AlignLeft | Qt::AlignTop, "W").height();
        const uint64_t sample_rate = _view.session().cur_snap_samplerate();
        QLineF *line;
        QLineF *const measure_lines = new QLineF[measure_line_count];
        line = measure_lines;
        int64_t x[DsoMeasureStages];
        int dso_xm_stage = 0;
        if (_action_type == DSO_XM_STEP1)
            dso_xm_stage = 1;
        else if(_action_type == DSO_XM_STEP2)
            dso_xm_stage = 2;
        else
            dso_xm_stage = 3;

        for (int i = 0; i < dso_xm_stage; i++) {
            x[i] = _view.index2pixel(_dso_xm_index[i]);
        }
        measure_line_count = 0;
        if (dso_xm_stage > 0) {
            *line++ = QLine(x[0], _dso_xm_y - 10,
                           x[0], _dso_xm_y + 10);
            measure_line_count += 1;
        }
        if (dso_xm_stage > 1) {
            *line++ = QLine(x[1], _dso_xm_y - 10,
                           x[1], _dso_xm_y + 10);
            *line++ = QLine(x[0], _dso_xm_y,
                           x[1], _dso_xm_y);
            _mm_width_time = _view.get_ruler()->format_real_time(_dso_xm_index[1] - _dso_xm_index[0], sample_rate);

            // -- width show
            const QString w_ctr = "W="+_mm_width_time;
            int w_rect_width = p.boundingRect(0, 0, INT_MAX, INT_MAX,
                                              Qt::AlignLeft | Qt::AlignVCenter, w_ctr).width();
            p.drawText(QRect(x[0]+10, _dso_xm_y - text_height, w_rect_width, text_height), w_ctr);
            measure_line_count += 2;
        }
        if (dso_xm_stage > 2) {
            *line++ = QLineF(x[0], _dso_xm_y + 20,
                           x[0], _dso_xm_y + 40);
            *line++ = QLineF(x[0], _dso_xm_y + 30,
                           x[2], _dso_xm_y + 30);
            *line++ = QLineF(x[2], _dso_xm_y + 20,
                           x[2], _dso_xm_y + 40);
            _mm_period_time = _view.get_ruler()->format_real_time(_dso_xm_index[2] - _dso_xm_index[0], sample_rate);
            _mm_freq = _view.get_ruler()->format_real_freq(_dso_xm_index[2] - _dso_xm_index[0], sample_rate);
            _mm_duty = QString::number((_dso_xm_index[1] - _dso_xm_index[0]) * 100.0 / (_dso_xm_index[2] - _dso_xm_index[0]), 'f', 2)+"%";

            // -- period show
            const QString p_ctr = "P="+_mm_period_time;
            int p_rect_width = p.boundingRect(0, 0, INT_MAX, INT_MAX,
                                              Qt::AlignLeft | Qt::AlignVCenter, p_ctr).width();
            p.drawText(QRect(x[0]+10, _dso_xm_y + 30 - text_height, p_rect_width, text_height), p_ctr);

            // -- frequency show
            const QString f_ctr = "F="+_mm_freq;
            int f_rect_width = p.boundingRect(0, 0, INT_MAX, INT_MAX,
                                              Qt::AlignLeft | Qt::AlignVCenter, f_ctr).width();
            p.drawText(QRect(x[0]+20 + p_rect_width, _dso_xm_y + 30 - text_height, f_rect_width, text_height), f_ctr);

            // -- duty show
            const QString d_ctr = "D="+_mm_duty;
            int d_rect_width = p.boundingRect(0, 0, INT_MAX, INT_MAX,
                                              Qt::AlignLeft | Qt::AlignVCenter, d_ctr).width();
            p.drawText(QRect(x[1]+10, _dso_xm_y - 0.5*text_height, d_rect_width, text_height), d_ctr);

            measure_line_count += 3;
        }
        p.drawLines(measure_lines, measure_line_count);
        delete[] measure_lines;
        if (dso_xm_stage < DsoMeasureStages) {
            p.drawLine(x[dso_xm_stage-1], _dso_xm_y,
                       _mouse_point.x(), _dso_xm_y);
            p.drawLine(_mouse_point.x(), 0,
                       _mouse_point.x(), height());
        }
        measure_updated();
    }

    if (_action_type == LOGIC_EDGE
            && _view.session().have_view_data()){
        p.setPen(active_color);
        p.drawLine(QLineF(_cur_preX, _cur_midY-5, _cur_preX, _cur_midY+5));
        p.drawLine(QLineF(_cur_aftX, _cur_midY-5, _cur_aftX, _cur_midY+5));
        p.drawLine(QLineF(_cur_preX, _cur_midY, _cur_aftX, _cur_midY));
        p.setPen(QPen(active_color, 1, Qt::DashLine));
        p.drawLine(QLineF(_cur_preX, _cur_midY, _cur_preX, hoverpoint_y));
        p.drawLine(QLineF(_cur_aftX, _cur_midY, _cur_aftX, hoverpoint_y));
        int typical_width = p.boundingRect(0, 0, INT_MAX, INT_MAX,
            Qt::AlignLeft | Qt::AlignTop, _em_edges).width();
        typical_width = max(typical_width, p.boundingRect(0, 0, INT_MAX, INT_MAX,
            Qt::AlignLeft | Qt::AlignTop, _em_rising).width());
        typical_width = max(typical_width, p.boundingRect(0, 0, INT_MAX, INT_MAX,
            Qt::AlignLeft | Qt::AlignTop, _em_falling).width());

        typical_width = typical_width + 60;

        const double width = _view.get_view_width();
        const double height = _view.viewport()->height();
        const double left = hoverpoint_x;
        const double top = hoverpoint_y;
        const double right = left + typical_width;
        const double bottom = top + 60;
        QPointF org_pos = QPointF(right > width ? left - typical_width : left, bottom > height ? top - 80 : top);
        QRectF measure_rect = QRectF(org_pos.x(), org_pos.y(), (double)typical_width, 60.0);
        QRectF measure1_rect = QRectF(org_pos.x(), org_pos.y(), (double)typical_width, 20.0);
        QRectF measure2_rect = QRectF(org_pos.x(), org_pos.y()+20, (double)typical_width, 20.0);
        QRectF measure3_rect = QRectF(org_pos.x(), org_pos.y()+40, (double)typical_width, 20.0);

        p.setPen(Qt::NoPen);
        p.setBrush(back.black() > 0x80 ? View::TransparentLightBlue : View::TransparentLightYellow);
        p.drawRect(measure_rect);

        p.setPen(active_color);
        p.drawText(measure1_rect, Qt::AlignRight | Qt::AlignVCenter, _em_edges);
        p.drawText(measure2_rect, Qt::AlignRight | Qt::AlignVCenter, _em_rising);
        p.drawText(measure3_rect, Qt::AlignRight | Qt::AlignVCenter, _em_falling);
    }

    if (_action_type == LOGIC_JUMP) {
        p.setPen(active_color);
        p.setBrush(Qt::NoBrush);
        const QPoint pre_points[] = {
            QPoint(_cur_preX, _cur_preY),
            QPoint(_cur_preX-1, _cur_preY-1),
            QPoint(_cur_preX+1, _cur_preY-1),
            QPoint(_cur_preX-1, _cur_preY+1),
            QPoint(_cur_preX+1, _cur_preY+1),
            QPoint(_cur_preX-2, _cur_preY-2),
            QPoint(_cur_preX+2, _cur_preY-2),
            QPoint(_cur_preX-2, _cur_preY+2),
            QPoint(_cur_preX+2, _cur_preY+2),
        };
        p.drawPoints(pre_points, countof(pre_points));
        if (abs(_cur_aftX - _cur_preX) + abs(_cur_aftY - _cur_preY) > 20) {
            if (_edge_hit) {
                const QPoint aft_points[] = {
                    QPoint(_cur_aftX, _cur_aftY),
                    QPoint(_cur_aftX-1, _cur_aftY-1),
                    QPoint(_cur_aftX+1, _cur_aftY-1),
                    QPoint(_cur_aftX-1, _cur_aftY+1),
                    QPoint(_cur_aftX+1, _cur_aftY+1),
                    QPoint(_cur_aftX-2, _cur_aftY-2),
                    QPoint(_cur_aftX+2, _cur_aftY-2),
                    QPoint(_cur_aftX-2, _cur_aftY+2),
                    QPoint(_cur_aftX+2, _cur_aftY+2),
                };
                p.drawPoints(aft_points, countof(aft_points));
            }
            int64_t delta = max(_edge_start, _edge_end) - min(_edge_start, _edge_end);
            QString delta_text = _view.get_index_delta(_edge_start, _edge_end) +
                                 "/" + QString::number(delta);
            QFontMetrics fm = this->fontMetrics();

            const int rectW = fm.boundingRect(delta_text).width() + 60;
            const int rectH = fm.height() + 10;

            const int rectY = (height() - hoverpoint_x < rectH + 20) ? hoverpoint_y - 10 - rectH : hoverpoint_y + 20;
            const int rectX = (width() - hoverpoint_x < rectW) ? hoverpoint_x - rectW : hoverpoint_x;
            QRectF jump_rect = QRectF(rectX, rectY, rectW, rectH);

            p.setPen(Qt::NoPen);
            p.setBrush(View::TransparentLightBlue);
            p.drawRect(jump_rect);

            p.setPen(active_color);
            p.setBrush(Qt::NoBrush);
            p.drawText(jump_rect, Qt::AlignCenter | Qt::AlignVCenter, delta_text);

            QPainterPath path(QPoint(_cur_preX, _cur_preY));
            QPoint c1((_cur_preX+_cur_aftX)/2, _cur_preY);
            QPoint c2((_cur_preX+_cur_aftX)/2, _cur_aftY);
            path.cubicTo(c1, c2, QPoint(_cur_aftX, _cur_aftY));
            p.drawPath(path);
        }
    }
}

QString Viewport::get_measure(QString option)
{
    if(option.compare("width_time") == 0)
        return _mm_width_time;
    else if (option.compare("width_samples") == 0)
        return _mm_width_samples;
    else if (option.compare("period_time") == 0)
        return _mm_period_time;
    else if (option.compare("period_samples") == 0)
        return _mm_period_samples;
    else if (option.compare("frequency") == 0)
        return _mm_freq;
    else if (option.compare("duty") == 0)
        return _mm_duty;
    else
        return View::Unknown_Str;
}

void Viewport::paintAnnotationHover(QPainter &p, QColor fore, QColor back)
{
    const AnnotationHover &h = _ann_hover;
    QColor active_color = back.black() > 0x80 ? View::Orange : View::Purple;
    QColor active_color2 = back.black() > 0x80 ? Qt::yellow : Qt::darkRed;

    // Mark the annotation's ends, like the edges of a logic measurement, so
    // they can be lined up with the signals. Positions as DecodeTrace draws
    // them.
    const double samples_per_pixel = (h.samplerate == 0.0 ? 1.0 : h.samplerate) * _view.scale();
    const double startX = h.start_sample / samples_per_pixel - _view.x_offset();
    const double endX = h.end_sample / samples_per_pixel - _view.x_offset();

    QColor edge_color = fore;
    edge_color.setAlpha(140);
    p.setPen(QPen(edge_color, 1, Qt::DashLine));
    p.drawLine(QLineF(startX, 0, startX, _view.get_view_height()));
    if (h.end_sample != h.start_sample)
        p.drawLine(QLineF(endX, 0, endX, _view.get_view_height()));
    p.setPen(QPen(active_color, 1));
    p.drawLine(QLineF(startX, h.top, startX, h.bottom));
    if (h.end_sample != h.start_sample)
        p.drawLine(QLineF(endX, h.top, endX, h.bottom));

    if (!_measure_en)
        return;

    const double sc = _view.get_trace_font_scale();
    QFont font = p.font();
    font.setStretch(QFont::Unstretched);
    font.setBold(false);
    font.setPointSizeF(AppConfig::Instance().GetTraceFontSize() * sc);
    QFont value_font = font;
    value_font.setBold(true);

    const bool has_duration = h.end_sample > h.start_sample;
    const uint64_t length = has_duration ? h.end_sample - h.start_sample : 0;
    const QString duration_label = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_DECODE_DURATION), "Duration: ");
    const QString duration_time = h.samplerate > 0 ?
        _view.get_ruler()->format_real_time(length, (uint64_t)h.samplerate) : QString();
    const QString duration_samples = _view.get_ruler()->format_samples(length) + " "
        + L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SAMPLES), " samples");

    const double pad = 5.0 * sc;
    const double gap = 3.0 * sc;
    const double view_w = _view.get_view_width() - _view.verticalScrollBar()->geometry().width();
    // As for the logic popup: what the status bar covers is not ours.
    const double view_h = this->height() - _view.get_status_overlap();
    const int max_text_w = max(100, (int)(view_w - 2 * pad - MousePointerClearance - MouseEdgeClearance));
    const int wrap = Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap | Qt::TextWrapAnywhere;

    p.setFont(font);
    const QFontMetrics fm = p.fontMetrics();
    const int line_h = fm.height();
    const QRect title_r = p.boundingRect(QRect(0, 0, max_text_w, INT_MAX), wrap, h.row_title);
    int content_w = title_r.width();
    int duration_w = 0;
    if (has_duration) {
        duration_w = fm.horizontalAdvance(duration_label) +
            max(fm.horizontalAdvance(duration_time), fm.horizontalAdvance(duration_samples)) + (int)(20 * sc);
        content_w = max(content_w, duration_w);
    }
    p.setFont(value_font);
    const QRect value_r = h.text.isEmpty() ? QRect() :
        p.boundingRect(QRect(0, 0, max_text_w, INT_MAX), wrap, h.text);
    content_w = min(max(content_w, value_r.width()), max_text_w);

    double box_h = pad + title_r.height();
    if (!h.text.isEmpty())
        box_h += gap + value_r.height();
    if (has_duration)
        box_h += gap + (duration_time.isEmpty() ? 1 : 2) * line_h;
    box_h += pad;
    const double box_w = content_w + 2 * pad;

    const double left = _view.hover_point().x();
    const double top = _view.hover_point().y();
    double box_x, box_y;
    if (left + box_w > view_w)
        box_x = left - box_w - MouseEdgeClearance;
    else
        box_x = left + MousePointerClearance;
    if (top + box_h > view_h) {
        box_y = top - box_h - MousePointerClearance;
        if (left + box_w <= view_w)
            box_x = left + MouseEdgeClearance;
    } else {
        box_y = top + MousePointerClearance;
    }
    box_x = max(box_x, 0.0);
    box_y = max(box_y, 0.0);

    p.setPen(Qt::NoPen);
    p.setBrush(back.black() > 0x80 ? View::TransparentLightBlue : View::TransparentLightYellow);
    p.drawRect(QRectF(box_x, box_y, box_w, box_h));

    double y = box_y + pad;
    const double x = box_x + pad;

    p.setFont(font);
    p.setPen(active_color2);
    p.drawText(QRectF(x, y, content_w, title_r.height()), wrap, h.row_title);
    y += title_r.height();

    if (!h.text.isEmpty()) {
        y += gap;
        p.setFont(value_font);
        p.setPen(active_color);
        p.drawText(QRectF(x, y, content_w, value_r.height()), wrap, h.text);
        y += value_r.height();
    }

    if (has_duration) {
        y += gap;
        p.setFont(font);
        p.setPen(active_color);
        const QRectF row(x, y, content_w, line_h);
        p.drawText(row, Qt::AlignLeft | Qt::AlignVCenter, duration_label);
        if (!duration_time.isEmpty()) {
            p.drawText(row, Qt::AlignRight | Qt::AlignVCenter, duration_time);
            y += line_h;
        }
        p.drawText(QRectF(x, y, content_w, line_h), Qt::AlignRight | Qt::AlignVCenter, duration_samples);
    }
}

void Viewport::set_measure_en(int enable)
{
    if (enable == 0)
        _measure_en = false;
    else
        _measure_en = true;
}

void Viewport::start_trigger_timer(int msec)
{
    assert(msec > 0);
    _transfer_started = false;
    _timer_cnt = 0;
    _trigger_timer.start(msec);
}

void Viewport::stop_trigger_timer()
{
    _transfer_started = true;
    _timer_cnt = 0;
    _trigger_timer.stop();
}

void Viewport::on_trigger_timer()
{
    _timer_cnt++;

    if (!_is_checked_trig)
    {
        if (_view.session().get_device()->get_work_mode() == LOGIC
            && _view.session().get_device()->is_file() == false)
        {
            if (_view.session().is_triged()){
                _is_checked_trig = true;
                _view.get_viewstatus()->set_trig_time(_view.session().get_trig_time());
                _view.get_viewstatus()->update();
            }
        }
        else{
            _is_checked_trig = true;
        }
    }

    update(UpdateEventType::UPDATE_EV_GENERIC);  // To refresh the trigger status information.
}

void Viewport::on_drag_timer()
{
    const int64_t offset = _view.x_offset();
    const double scale = _view.scale();

    if (_view.session().is_stopped_status()
        && _drag_strength != 0
        && offset < _view.get_max_offset()
        && offset > _view.get_min_offset())
    {
        _view.set_scale_offset(scale, offset + _drag_strength);
        _drag_strength /= DragDamping;
        if (_drag_strength != 0) {
            _drag_timer.start(DragTimerIntervalMs);
        } else {
            _drag_timer.stop();
            set_action(NO_ACTION);
        }
    }
    else if (offset == _view.get_max_offset() ||
             offset == _view.get_min_offset()) {
        _drag_strength = 0;
        _drag_timer.stop();
        set_action(NO_ACTION);
    }
    else if (_action_type == NO_ACTION){
        _drag_strength = 0;
        _drag_timer.stop();
    }
}

void Viewport::set_need_update(bool update)
{
    _need_update = update;
}

void Viewport::show_wait_trigger()
{
    _waiting_trig %= (WaitLoopTime / SigSession::FeedInterval) * 4;
    _waiting_trig++;
    update(UpdateEventType::UPDATE_EV_GENERIC);
}

void Viewport::unshow_wait_trigger()
{
    _waiting_trig = 0;
    update(UpdateEventType::UPDATE_EV_GENERIC);
}

bool Viewport::get_dso_trig_moved()
{
    return _dso_trig_moved;
}

void Viewport::show_contextmenu(const QPoint& pos)
{
    // The X/Y cursor menu is a DSO-only concept; logic mode has no context
    // menu (the y-scale is reset by clicking the badge, see paintYScaleBadge).
    if(_cmenu &&
       _view.session().get_device()->get_work_mode() == DSO)
    {
        _cur_preX = pos.x();
        _cur_preY = pos.y();
        _cmenu->exec(QCursor::pos());
    }
}

bool Viewport::show_annotation_menu(const QPoint &pos)
{
    AnnotationHover ann;

    for (auto t : _view.session().get_decode_signals()) {
        if (!t->annotation_at(pos, ann))
            continue;

        QMenu menu(this);
        QAction *copy = menu.addAction(
            L_S(STR_PAGE_DLG, S_ID(IDS_DLG_COPY_ANNOTATION), "Copy annotation text"));
        QAction *copy_row = menu.addAction(
            L_S(STR_PAGE_DLG, S_ID(IDS_DLG_COPY_ANNOTATION_WITH_ROW), "Copy with row name"));

        // The longest of the annotation's texts, as in the hover popup.
        QAction *chosen = menu.exec(QCursor::pos());
        if (chosen == copy)
            QGuiApplication::clipboard()->setText(ann.text);
        else if (chosen == copy_row)
            QGuiApplication::clipboard()->setText(ann.row_title + ": " + ann.text);
        return true;
    }
    return false;
}

void Viewport::reset_yscale()
{
    _view.set_trace_height_factor(1.0);
    flash_yscale_badge();
}

void Viewport::on_yscale_hint_timeout()
{
    // Keep the badge fully visible while the pointer hovers over it; the
    // fade only (re)starts once the mouse leaves the badge.
    const bool hovered = !_yscale_badge_rect.isEmpty() && underMouse()
        && _yscale_badge_rect.contains(mapFromGlobal(QCursor::pos()));

    if (hovered) {
        _yscale_hint_clock.restart();
    }
    else if (_yscale_hint_clock.elapsed() >= YScaleBadgeDurationMs) {
        _yscale_hint_active = false;
        _yscale_hint_timer.stop();
        _yscale_badge_rect = QRect();
    }
    QWidget::update();
}

void Viewport::flash_yscale_badge()
{
    _yscale_hint_active = true;
    _yscale_hint_clock.restart();
    _yscale_hint_timer.start(YScaleBadgeTickMs);
    QWidget::update();
}

void Viewport::add_cursor_y()
{
    uint64_t index;
    index = _view.pixel2index(_cur_preX);
    _view.add_cursor(index);
    _view.show_cursors(true);
}

void Viewport::add_cursor_x()
{
    double ypos = (_cur_preY - _view.get_view_rect().top()) * 1.0 / _view.get_view_height();
    _view.add_xcursor(ypos, ypos);
    _view.show_xcursors(true);
}

void Viewport::UpdateLanguage()
{
    _yAction->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ADD_Y_CURSOR), "Add Y-cursor"));
    _xAction->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ADD_X_CURSOR), "Add X-cursor"));
}

void Viewport::UpdateTheme()
{
    _need_update = true;
    QWidget::update();
}

void Viewport::UpdateFont()
{
    QFont font = this->font();
    font.setPointSizeF(AppConfig::Instance().appOptions.fontSize);
    _yAction->setFont(font);
    _xAction->setFont(font);
}

} // namespace view
} // namespace pv
