/*
 * This file is part of the DSView project.
 * DSView is based on PulseView.
 *
 * Copyright (C) 2012 Joel Holdsworth <joel@airwebreathe.org.uk>
 * Copyright (C) 2013 DreamSourceLab <support@dreamsourcelab.com>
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

#include "ruler.h"
#include <assert.h>
#include <math.h>
#include <limits.h>
#include <algorithm>
#include <cmath>
#include <QMouseEvent>
#include <QPainter>
#include <QStyleOption>
#include <QCursor>
#include <vector>
#include "cursor.h"
#include "view.h"
#include "viewport.h"
#include "../sigsession.h"
#include "dsosignal.h"
#include "../dsvdef.h"
#include "../appcontrol.h"
#include "../config/appconfig.h"
#include "../ui/fn.h"
#include "../ui/contrast.h"


using namespace std;
using namespace Qt;

namespace pv {
namespace view {

const int Ruler::MinorTickSubdivision = 4;
const int Ruler::ScaleUnits[3] = {1, 2, 5};
const int Ruler::MinPeriodScale = 10;

const QString Ruler::SIPrefixes[9] =
	{"f", "p", "n", QChar(0x03BC), "m", "", "k", "M", "G"};
const QString Ruler::FreqPrefixes[9] =
    {"P", "T", "G", "M", "k", "", "", "", ""};
const int Ruler::FirstSIPrefixPower = -15;
const int Ruler::pricision = 2;

const int Ruler::HoverArrowSize = 4;

const int Ruler::CursorSelWidth = 20;

const int Ruler::CursorHsbColorTable[CURSOR_HSB_COLOR_TABLE_LENGTH] = {
    120,
    195,
    270,
    345,
    60, //5
    135,
    210,
    285,
    15,
    75, //10
    150,
    225,
    300,
    30,
    90, //15
    165,
    240,
    315,
    45,
    105, //20
    180,
    255,
};

Ruler::Ruler(View &parent) :
	QWidget(&parent),
	_view(parent),
    _cursor_sel_visible(false),
    _cursor_go_visible(false),
    _cursor_sel_x(-1),
    _grabbed_marker(NULL),
    _front_label(NULL),
    _hitCursor(false),
    _curs_moved(false)
{
	setMouseTracking(true);

	connect(&_view, SIGNAL(hover_point_changed()),
		this, SLOT(hover_point_changed()));
}

QColor Ruler::GetColorByCursorOrder(int order)
{
    assert(order > 0);

    int hsv = CursorHsbColorTable[(order - 1) % CURSOR_HSB_COLOR_TABLE_LENGTH];
    QColor color;

    // Translucent, so the waveform shows through; lighter or darker as the
    // canvas needs, so every cursor stands out from it.
    color.setHsv(hsv, 200, 200, 180);
    return ui::legible_on(color, AppConfig::Instance().GetCanvasColor());
}

QColor Ruler::GetTextColorOn(const QColor &fill, const QColor &background)
{
    // The colour seen: fill blended over the background by its alpha.
    const double a = fill.alphaF();
    auto channel = [a](double f, double b) {
        const double c = f * a + b * (1 - a);
        return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
    };
    const double l = 0.2126 * channel(fill.redF(), background.redF())
                   + 0.7152 * channel(fill.greenF(), background.greenF())
                   + 0.0722 * channel(fill.blueF(), background.blueF());

    // Whichever contrasts more (WCAG contrast ratio).
    return (l + 0.05) / 0.05 > 1.05 / (l + 0.05) ? QColor(Qt::black) : QColor(Qt::white);
}

QString Ruler::format_freq(double period, unsigned int precision)
{   
    if (period <= 0) {
        return View::Unknown_Str;
    } else {
        const int order = ceil(log10f(period));
        assert(order >= FirstSIPrefixPower);
        const int prefix = ceil((order - FirstSIPrefixPower) / 3.0f);
        const double multiplier = pow(10.0, max(-prefix * 3.0 - FirstSIPrefixPower, 0.0));

        /*
        QString s;
        QTextStream ts(&s);
        ts.setRealNumberPrecision(precision);
        ts << fixed << 1 / (period  * multiplier) <<
            FreqPrefixes[prefix] << "Hz";
        return s;
        */
       
        char buffer[50] = {0};
        char format[15] = {0};
        QString units = FreqPrefixes[prefix] + "Hz";
        sprintf(format, "%%.%df", (int)precision);       
        sprintf(buffer, format, 1 / (period * multiplier));
        strcat(buffer, units.toUtf8().data());
        return QString(buffer);
    }
}

QString Ruler::format_time(double t, int prefix,
    unsigned int precision, bool sign)
{ 
    const double multiplier = pow(10.0, -prefix * 3 - FirstSIPrefixPower + 6.0);

    /*
	QString s;
	QTextStream ts(&s);
	ts.setRealNumberPrecision(precision);
    ts << fixed << forcesign << (t  * multiplier) / 1000000.0 <<
		SIPrefixes[prefix] << "s";
	return s;
    */

    char buffer[50];
    char *b = buffer;
    char format[15];
    QString units = SIPrefixes[prefix] + "s";
    double v = (t * multiplier) / 1000000.0;
    // A value that rounds to zero is "+0.00", not "-0.00": the tick at the
    // trigger is often a hair below zero after the floating point steps.
    if (fabs(v) < 0.5 * pow(10.0, -(int)precision))
        v = 0.0;
    if(v >= 0 && sign) {
        *(b++) = '+';
    }
    sprintf(format, "%%.%df", (int)precision);   
    sprintf(b, format, v);
    strcat(b, units.toUtf8().data());
    return QString(buffer);
}

QString Ruler::format_time(double t)
{
    return format_time(t, _cur_prefix);
}

QString Ruler::format_real_time(int64_t delta_index, uint64_t sample_rate, bool sign)
{
    double v1 = (double)std::pow(10, 12) / (double)sample_rate;
    double delta_time_double = v1 * delta_index;
    int64_t delta_time = v1 * delta_index;

    if (delta_time_double > INT64_MAX || delta_time_double < INT64_MIN){
        return "INF";
    }

    if (delta_time == 0) {
        return "0";
    }

    int zero = 0;
    int prefix = (int)floor(log10(abs(delta_time)));
    while(delta_time == (delta_time/10*10)) {
        delta_time /= 10;
        zero++;
    }

    return format_time(delta_time / std::pow(10.0, 12-zero), prefix/3+1,
                       prefix/3*3 > zero ? prefix/3*3 - zero : 0, sign);
}

QString Ruler::format_real_freq(int64_t delta_index, uint64_t sample_rate)
{
    const double delta_period = delta_index * 1.0 / sample_rate;
    return format_freq(delta_period);
}

QString Ruler::format_samples(int64_t delta_index, bool sign) {
    char buffer[50];
    char *b = buffer;
    if(delta_index > 0 && sign) {
        *(b++) = '+';
    }
    sprintf(b, "%ld", delta_index);
    return QString(buffer);
}

TimeMarker* Ruler::get_grabbed_cursor()
{
    return _grabbed_marker;
}

void Ruler::set_grabbed_cursor(TimeMarker *grabbed_marker)
{
    _grabbed_marker = grabbed_marker;
    _grabbed_marker->set_grabbed(true);
}

void Ruler::rel_grabbed_cursor()
{
    if (_grabbed_marker) {
        _grabbed_marker->set_grabbed(false);
        _grabbed_marker = NULL;
    }
}

void Ruler::paintEvent(QPaintEvent*)
{   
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
    font.setPointSizeF(fSize);
    p.setFont(font);

    SigSession *session = AppControl::Instance()->GetSession();

    // Draw tick mark
    if (session->get_device()->get_work_mode() == DSO)
        draw_osc_tick_mark(p);
    else
        draw_logic_tick_mark(p);

    p.setRenderHint(QPainter::Antialiasing, true);

    if (session->get_device()->get_work_mode() == LOGIC) {
        draw_cursor_delta(p);
    }

	// Draw the hover mark
	draw_hover_mark(p);

    // Draw cursor selection
    if (_cursor_sel_visible || _cursor_go_visible) {
        draw_cursor_sel(p);
    }

	p.end();
}

void Ruler::mouseMoveEvent(QMouseEvent *e)
{
    (void)e;

    if (_grabbed_marker) {
        int msx = _view.hover_point().x();
        if (msx < 0)
            msx = 0;   
        int body_width = _view.get_body_width();
        if (msx > body_width)
            msx = body_width;

        uint64_t index = _view.pixel2index(msx);
        _grabbed_marker->set_index(index);
        _view.cursor_moving();
        _curs_moved = true;
    }

    update();
    _view.viewport()->update();
}

void Ruler::leaveEvent(QEvent *)
{
    _cursor_sel_visible = false;
    _cursor_go_visible = false;
    update();
}

void Ruler::mousePressEvent(QMouseEvent *event)
{
    if (event->button() & Qt::LeftButton) {
        bool visible;
        auto &cursor_list = _view.get_cursorList();

        if (!_cursor_sel_visible && cursor_list.size()) {
            _view.show_cursors(true);

            // The label drawn on top gets the click first.
            std::vector<Cursor*> hit_order;
            for (auto c : cursor_list) {
                if (c == _front_label)
                    hit_order.insert(hit_order.begin(), c);
                else
                    hit_order.push_back(c);
            }
            auto i = hit_order.begin();

            while (i != hit_order.end()) {
                const QRect cursor_rect((*i)->get_label_rect(rect(), visible));
                if ((*i)->get_close_rect(cursor_rect).contains(event->pos())) {
                    if (*i == _front_label)
                        _front_label = NULL;
                    _view.del_cursor(*i);

                    if (cursor_list.empty()) {
                        _cursor_sel_visible = false;
                        _view.show_cursors(false);
                    }
                    _hitCursor = true;
                    break;
                }

                if (cursor_rect.contains(event->pos())) {
                    set_grabbed_cursor(*i);
                    _cursor_sel_visible = false;
                    _cursor_go_visible = false;
                    _hitCursor = true;
                    break;
                }
                i++;
            }
        }
    }
}

Cursor* Ruler::cursor_label_at(const QPoint &pos)
{
    // In the order a left click hits them: the label drawn on top first.
    std::vector<Cursor*> hit_order;
    for (auto c : _view.get_cursorList()) {
        if (c == _front_label)
            hit_order.insert(hit_order.begin(), c);
        else
            hit_order.push_back(c);
    }

    for (auto c : hit_order) {
        bool visible;
        const QRect r = c->get_label_rect(rect(), visible);
        if (visible && r.contains(pos))
            return c;
    }
    return NULL;
}

void Ruler::mouseReleaseEvent(QMouseEvent *event)
{
    bool updatedCursor = false;

    if (event->button() & Qt::LeftButton) {
        if (!_hitCursor && !_grabbed_marker) {
            if (!_cursor_go_visible) {
                if (!_cursor_sel_visible) {
                    _cursor_sel_x = event->pos().x();
                    _cursor_sel_visible = true;                                    
                } 
                else {
                    int overCursor;
                    int msx = _cursor_sel_x;
                    if (msx < 0)
                        msx = 0;
                    
                    int body_width = _view.get_body_width();
                    if (msx > body_width)
                        msx = body_width;

                    auto &cursor_list = _view.get_cursorList();
                    uint64_t index = _view.pixel2index(_cursor_sel_x);
                    overCursor = in_cursor_sel_rect(event->pos());

                    if (overCursor == 0) {
                        _view.add_cursor(index);
                        _view.show_cursors(true);
                        updatedCursor = true;
                    }
                    else if (overCursor > 0) {
                        auto i = cursor_list.begin();

                        while (--overCursor != 0){
                            i++;
                        }

                        (*i)->set_index(index);
                        updatedCursor = true;
                        _view.cursor_moved();
                    }
                    _cursor_sel_visible = false;
                }
            } 
            else {
                int overCursor;
                overCursor = in_cursor_sel_rect(event->pos());
                const int numbered = _view.get_cursorList().size();

                if (overCursor > 0 && overCursor <= numbered) {
                    _view.set_cursor_middle(overCursor - 1);
                }
                else if (overCursor > numbered) {
                    // The search or trigger cursor, after the numbered ones.
                    auto markers = _view.marker_cursors();
                    const unsigned int m = overCursor - numbered - 1;
                    if (m < markers.size())
                        _view.set_cursor_middle(markers[m].cursor);
                }

                _cursor_go_visible = false;
            }
        }

        if (_curs_moved && _grabbed_marker) {
            rel_grabbed_cursor();
            _hitCursor = false;
            _curs_moved = false;
            _view.cursor_moved();
        }

        if (_hitCursor && !_grabbed_marker) {
            _hitCursor = false;
        }
    }

    if (event->button() & Qt::RightButton) {
        // On a cursor's label (logic mode): that cursor's menu, to delete
        // the data before or after it.
        Cursor *labelled = NULL;
        if (!_cursor_sel_visible && !_cursor_go_visible && _view.cursors_shown()
            && _view.session().get_device()->get_work_mode() == LOGIC)
            labelled = cursor_label_at(event->pos());

        if (labelled != NULL) {
            _view.show_cursor_menu(labelled, mapToGlobal(event->pos()));
            update();
            return;
        }

        if (!_cursor_sel_visible) {
            if (!_cursor_go_visible) {
                _cursor_sel_x = event->pos().x();
                _cursor_go_visible = true;
            }
        } else {
            int overCursor;
            overCursor = in_cursor_sel_rect(event->pos());
            auto &cursor_list = _view.get_cursorList();

            if (overCursor > 0) {
                auto i = cursor_list.begin();

                while (--overCursor != 0){
                    i++;
                }

                _view.del_cursor(*i);
            }

            if (cursor_list.empty()) {
                _cursor_sel_visible = false;
                _view.show_cursors(false);
            }
        }
    }

    update();

    if (updatedCursor) {
        _view.viewport()->update();
    }
}

void Ruler::draw_logic_tick_mark(QPainter &p)
{
    using namespace Qt;

    if (_view.session().get_device()->have_instance() == false){
        return;
    }

    AppConfig &app = AppConfig::Instance();

    const double SpacingIncrement = 32.0;
    const double MinValueSpacing = 16.0;
    const int ValueMargin = 5;
    const uint64_t samplerate = _view.session().cur_snap_samplerate();
    const double abs_min_period = 10.0 / samplerate;

    double min_width = SpacingIncrement;
    double typical_width;
    double tick_period = 0;
    double scale = _view.scale();
    int64_t offset = _view.x_offset();

    const uint64_t cur_period_scale = ceil((scale * min_width) / abs_min_period);

    const bool isShowSamples = app.appOptions.rulerTimeUnits == RULER_UNIT_SAMPLES;

    // Find tick spacing, and number formatting that does not cause
    // value to collide.
    _min_period = cur_period_scale * abs_min_period;

    const int order = (int)floorf(log10f(scale * _view.get_view_width()));
    //const double order_decimal = pow(10, order);
    const unsigned int prefix = (order - FirstSIPrefixPower) / 3;
    _cur_prefix = prefix;
    assert(prefix < countof(SIPrefixes));

    /* calculate time/samples relative to the time origin: the trigger, or
       the capture start (View::time_origin()) */
    uint64_t trigger_pos = _view.time_origin();
    double trigger_time = (double)trigger_pos / (double)samplerate;
    double time_prep = (double)offset * scale - ((double)trigger_pos / (double)samplerate);
    // Positions from the capture start have no sign. The labels between two
    // major ticks, counted from the last one, keep theirs.
    const bool sign = _view.time_from_trigger();
//    uint64_t samples_prep = (double)offset * scale * (double)samplerate - trigger_pos;

    /* Previously, here the bounding box width of the actual printed time was
       used for space calculations. Since the width fluctuates based on the
       numbers comprising the timestamp, this method could lead to undesired
       flickering of the ruler as it rapidly switched between two scales
       while scrolling.
       Instead, now the string length of the formatted time, multiplied by a
       fixed character width (of character "8") is used now which is stable. */
    typical_width = p.boundingRect(0, 0, INT_MAX, INT_MAX, AlignLeft | AlignTop, "8").width()
                  * (isShowSamples ? format_samples((double)(offset + _view.get_view_width()) // rightmost visible sample number
                                                     * scale * (double)samplerate).length()
                                   : format_time(time_prep, prefix).length())
                  + MinValueSpacing;
    do
    {
        tick_period += _min_period;

    } while(typical_width > tick_period / scale);

    const int text_height = p.boundingRect(0, 0, INT_MAX, INT_MAX,
        AlignLeft | AlignTop, "8").height();

    // Draw the tick marks
    QColor fore(QWidget::palette().color(QWidget::foregroundRole()));
    fore.setAlpha(View::ForeAlpha);
    p.setPen(fore);

    const double minor_tick_period = tick_period / MinPeriodScale;
    const int minor_order = (int)floorf(log10f(minor_tick_period));
    //const double minor_order_decimal = pow(10, minor_order);
    const unsigned int minor_prefix = (minor_order - FirstSIPrefixPower) / 3;
    assert(minor_prefix < countof(SIPrefixes));

    const double first_major_division =
        floor(time_prep / tick_period);
    const double first_minor_division =
        floor(time_prep / minor_tick_period + 1);
    const double t0 = first_major_division * tick_period;

    int division = (int)round(first_minor_division -
        first_major_division * MinPeriodScale) - 1;

    const int major_tick_y1 = text_height + ValueMargin * 3;
    const int tick_y2 = height();
    const int minor_tick_y1 = (major_tick_y1 + tick_y2) / 2;

    int x;

    const double inc_text_width = p.boundingRect(0, 0, INT_MAX, INT_MAX,
                                                 AlignLeft | AlignTop,
                                                 isShowSamples ? "8"
                                                               : format_time(minor_tick_period,
                                                                             minor_prefix)
                                                 ).width() + MinValueSpacing;
    do {
        const double t = t0 + division * minor_tick_period;
        const double major_t = t0 + floor(division / MinPeriodScale) * tick_period;

        // for absolute viewport X calculation, offset the trigger time again that
        // we subtracted for trigger relative time calculation
        x = (t + trigger_time) / scale - offset;

        if (division % MinPeriodScale == 0)
        {
            // Draw a major tick
            p.drawText(x, 2 * ValueMargin, 0, text_height,
                AlignCenter | AlignTop | TextDontClip,
                isShowSamples ? format_samples(round(t * (double)samplerate), sign)
                              : format_time(t, prefix, pricision, sign));
            p.drawLine(QPoint(x, major_tick_y1),
                QPoint(x, tick_y2));
        }
        else
        {
            // Draw a minor tick
            if (minor_tick_period / scale > 2 * typical_width)
                p.drawText(x, 2 * ValueMargin, 0, text_height,
                    AlignCenter | AlignTop | TextDontClip,
                    isShowSamples ? format_samples(round(t * (double)samplerate), sign)
                                  : format_time(t, prefix, pricision, sign));
            //else if ((tick_period / scale > width() / 4) && (minor_tick_period / scale > inc_text_width))
            else if (minor_tick_period / scale > 1.1 * inc_text_width ||
                     tick_period / scale > _view.get_view_width())
                p.drawText(x, 2 * ValueMargin, 0, minor_tick_y1 + ValueMargin,
                    AlignCenter | AlignTop | TextDontClip,
                    isShowSamples ? format_samples(round((t - major_t) * (double)samplerate))
                                  : format_time(t - major_t, minor_prefix));
            p.drawLine(QPoint(x, minor_tick_y1),
                QPoint(x, tick_y2));
        }

        division++;

    } while (x < rect().right());

    // Draw the cursors
    bool bWorkStoped = _view.session().is_stopped_status();
    paint_cursor_labels(p, prefix, bWorkStoped, isShowSamples);

    if (_view.trig_cursor_shown()) {
        _view.get_trig_cursor()->paint_fix_label(p, rect(), prefix, 'T', _view.get_trig_cursor()->get_color(), false, isShowSamples,
                                                 2 * ValueMargin + text_height - 1);
    }
    if (_view.search_cursor_shown()) {
        _view.get_search_cursor()->paint_fix_label(p, rect(), prefix, 'S', _view.get_search_cursor()->get_color(), true, isShowSamples);
    }
}

void Ruler::draw_osc_tick_mark(QPainter &p)
{
    using namespace Qt;

    const double MinValueSpacing = 16.0;
    const int ValueMargin = 5;

    double typical_width;
    double tick_period = 0;
    double scale = _view.scale();
    int64_t offset = 0;

    // Find tick spacing, and number formatting that does not cause
    // value to collide.
    _min_period = _view.session().get_device()->get_time_base() * std::pow(10.0, -9.0);

    const int order = (int)floorf(log10f(scale * _view.get_view_width()));
    //const double order_decimal = pow(10, order);
    const unsigned int prefix = (order - FirstSIPrefixPower) / 3;
    _cur_prefix = prefix;
    assert(prefix < countof(SIPrefixes));
    typical_width = p.boundingRect(0, 0, INT_MAX, INT_MAX,
        AlignLeft | AlignTop, format_time(offset * scale,
        prefix)).width() + MinValueSpacing;
    do
    {
        tick_period += _min_period;

    } while(typical_width > tick_period / scale);

    const int text_height = p.boundingRect(0, 0, INT_MAX, INT_MAX,
        AlignLeft | AlignTop, "8").height();

    // Draw the tick marks
    QColor fore(QWidget::palette().color(QWidget::foregroundRole()));
    fore.setAlpha(View::ForeAlpha);
    p.setPen(fore);

    const double minor_tick_period = tick_period / MinPeriodScale;
    const int minor_order = (int)floorf(log10f(minor_tick_period));
    //const double minor_order_decimal = pow(10, minor_order);
    const unsigned int minor_prefix = (minor_order - FirstSIPrefixPower) / 3;
    assert(minor_prefix < countof(SIPrefixes));

    const double first_major_division =
        floor(offset * scale / tick_period);
    const double first_minor_division =
        floor(offset * scale / minor_tick_period + 1);
    const double t0 = first_major_division * tick_period;

    int division = (int)round(first_minor_division -
        first_major_division * MinPeriodScale) - 1;

    const int major_tick_y1 = text_height + ValueMargin * 3;
    const int tick_y2 = height();
    const int minor_tick_y1 = (major_tick_y1 + tick_y2) / 2;

    int x;

    const double inc_text_width = p.boundingRect(0, 0, INT_MAX, INT_MAX,
                                                 AlignLeft | AlignTop,
                                                 format_time(minor_tick_period,
                                                             minor_prefix)).width() + MinValueSpacing;
    do {
        const double t = t0 + division * minor_tick_period;
        const double major_t = t0 + floor(division / MinPeriodScale) * tick_period;

        x = t / scale - offset;

        if (division % MinPeriodScale == 0)
        {
            // Draw a major tick
            p.drawText(x, 2 * ValueMargin, 0, text_height,
                AlignCenter | AlignTop | TextDontClip,
                format_time(t, prefix));
            p.drawLine(QPoint(x, major_tick_y1), QPoint(x, tick_y2));
        }
        else
        {
            // Draw a minor tick
            if (minor_tick_period / scale > 2 * typical_width)
                p.drawText(x, 2 * ValueMargin, 0, text_height,
                    AlignCenter | AlignTop | TextDontClip,
                    format_time(t, prefix));
            //else if ((tick_period / scale > width() / 4) && (minor_tick_period / scale > inc_text_width))
            else if (minor_tick_period / scale > 1.1 * inc_text_width ||
                     tick_period / scale > _view.get_view_width())
                p.drawText(x, 2 * ValueMargin, 0, minor_tick_y1 + ValueMargin,
                    AlignCenter | AlignTop | TextDontClip,
                    format_time(t - major_t, minor_prefix));
            p.drawLine(QPoint(x, minor_tick_y1), QPoint(x, tick_y2));
        }

        division++;

    } while (x < rect().right());

    // Draw the cursors
    bool bWorkStoped = _view.session().is_stopped_status();
    paint_cursor_labels(p, prefix, bWorkStoped, false);
    
    if (_view.trig_cursor_shown()) {
        _view.get_trig_cursor()->paint_fix_label(p, rect(), prefix, 'T', _view.get_trig_cursor()->get_color(), false, false,
                                                 2 * ValueMargin + text_height - 1);
    }
    if (_view.search_cursor_shown()) {
        _view.get_search_cursor()->paint_fix_label(p, rect(), prefix, 'S', _view.get_search_cursor()->get_color(), true, false);
    }
}

void Ruler::paint_cursor_labels(QPainter &p, unsigned int prefix, bool has_hoff, bool show_samples)
{
    const int LabelGap = 2;

    auto &cursor_list = _view.get_cursorList();
    if (cursor_list.empty()) {
        _front_label = NULL;
        return;
    }

    const QPoint mouse = underMouse() ? mapFromGlobal(QCursor::pos()) : QPoint(-1, -1);

    // Full-size labels first, to find the ones that would overlap.
    std::vector<std::pair<Cursor*, QRect>> labels;
    for (auto cursor : cursor_list) {
        bool visible;
        cursor->set_label_compact(false);
        cursor->prepare_label(p, show_samples);
        const QRect r = cursor->get_label_rect(rect(), visible, has_hoff);
        if (visible)
            labels.push_back(std::make_pair(cursor, r));
    }

    for (size_t i = 0; i < labels.size(); i++) {
        for (size_t j = i + 1; j < labels.size(); j++) {
            if (labels[i].second.adjusted(-LabelGap, 0, LabelGap, 0).intersects(labels[j].second)) {
                labels[i].first->set_label_compact(true);
                labels[j].first->set_label_compact(true);
            }
        }
    }

    // The label being dragged, or under the mouse, is drawn in full on top.
    // Once expanded, it stays so while the mouse is anywhere on it.
    Cursor *front = NULL;
    for (auto &l : labels) {
        if (l.first == _grabbed_marker)
            front = l.first;
    }
    if (front == NULL && _front_label != NULL) {
        for (auto &l : labels) {
            if (l.first == _front_label && l.second.contains(mouse))
                front = l.first;
        }
    }
    if (front == NULL) {
        for (auto &l : labels) {
            bool visible;
            if (l.first->get_label_rect(rect(), visible, has_hoff).contains(mouse)) {
                front = l.first;
                break;
            }
        }
    }
    _front_label = front;
    if (front != NULL)
        front->set_label_compact(false);

    for (auto &l : labels) {
        if (l.first != front)
            l.first->paint_label(p, rect(), prefix, has_hoff, show_samples);
    }
    if (front != NULL)
        front->paint_label(p, rect(), prefix, has_hoff, show_samples);
}

void Ruler::draw_hover_mark(QPainter &p)
{
    const double x = _view.hover_point().x();

	if (x == -1 || _grabbed_marker)
		return;

    QColor fore(QWidget::palette().color(QWidget::foregroundRole()));
    p.setPen(fore);
    p.setBrush(fore);

	const int b = height() - 1;
    for (int i = 0; i < HoverArrowSize; i++)
        for (int j = -i; j <= i; j++)
            p.drawPoint(x-j, b-i);
}

void Ruler::draw_cursor_sel(QPainter &p)
{
    if (_cursor_sel_x == -1)
        return;

    p.setPen(QPen(Qt::NoPen));
    p.setBrush(View::Blue);

    const QPoint pos = QPoint(_view.hover_point().x(), _view.hover_point().y());
    if (in_cursor_sel_rect(pos) == 0)
        p.setBrush(View::Orange);

    const int y = height();
    const QRectF selRect = get_cursor_sel_rect(0);
    const QPointF del_points[] = {
        QPointF(_cursor_sel_x + CursorSelWidth / 2, (selRect.top() + CursorSelWidth / 2)),
        QPointF((selRect.left() + selRect.right()) / 2, selRect.top()),
        selRect.topLeft(),
        selRect.bottomLeft(),
        QPointF((selRect.left() + selRect.right()) / 2, selRect.bottom())
    };
    const QPointF points[] = {
        QPointF(_cursor_sel_x, y),
        selRect.bottomLeft(),
        selRect.topLeft(),
        selRect.topRight(),
        selRect.bottomRight()
    };
    p.drawPolygon((_cursor_go_visible ? del_points : points), countof(points));

    auto &cursor_list = _view.get_cursorList();

    if (!cursor_list.empty()) {
        int index = 1;

        for (auto curosr : cursor_list) {
            const QRectF cursorRect = get_cursor_sel_rect(index);
            p.setPen(QPen(Qt::black, 1, Qt::DotLine));
            p.drawLine(cursorRect.left(), cursorRect.top() + 3,
                       cursorRect.left(), cursorRect.bottom() - 3);
            p.setPen(QPen(Qt::NoPen));

            if (in_cursor_sel_rect(pos) == index)
                p.setBrush(View::Orange);
            else
                p.setBrush(curosr->get_color());

            p.drawRect(cursorRect);
            p.setPen(Qt::black);
            p.drawText(cursorRect, Qt::AlignCenter | Qt::AlignVCenter, QString::number(index));
            index++;
        }
    }

    // To go to: the search and trigger cursors, in their colours.
    if (_cursor_go_visible) {
        int index = cursor_list.size() + 1;
        const QColor background = palette().color(backgroundRole());

        for (auto &m : _view.marker_cursors()) {
            const QRectF cursorRect = get_cursor_sel_rect(index);
            p.setPen(QPen(Qt::black, 1, Qt::DotLine));
            p.drawLine(cursorRect.left(), cursorRect.top() + 3,
                       cursorRect.left(), cursorRect.bottom() - 3);
            p.setPen(QPen(Qt::NoPen));

            const QColor fill = (in_cursor_sel_rect(pos) == index)
                                    ? View::Orange : m.cursor->get_color();
            p.setBrush(fill);
            p.drawRect(cursorRect);
            p.setPen(GetTextColorOn(fill, background));
            p.drawText(cursorRect, Qt::AlignCenter | Qt::AlignVCenter, QString(m.label));
            index++;
        }
    }
}

int Ruler::cursor_sel_count()
{
    int count = _view.get_cursorList().size();
    if (_cursor_go_visible)
        count += _view.marker_cursors().size();
    return count;
}

int Ruler::in_cursor_sel_rect(QPointF pos)
{
    if (_cursor_sel_x == -1)
        return -1;

    const int count = cursor_sel_count();

    for (int i = 0; i < count + 1; i++) {
        const QRectF cursorRect = get_cursor_sel_rect(i);
        if (cursorRect.contains(pos))
            return i;
    }

    return -1;
}

QRectF Ruler::get_cursor_sel_rect(int index)
{
    if (_cursor_sel_x == -1)
        return QRectF(-1, -1, 0, 0);
    const int y = height();
    return QRectF(_cursor_sel_x - (0.5 - index) * CursorSelWidth,
                  y - 1.3 * CursorSelWidth,
                  CursorSelWidth, CursorSelWidth);
}

void Ruler::hover_point_changed()
{
	update();
}

void Ruler::draw_cursor_delta(QPainter &p)
{
    const int Gap = 4;

    Viewport *viewport = _view.get_time_view();
    const QPoint hover = _view.hover_point();
    const uint64_t samplerate = _view.session().cur_snap_samplerate();

    if (!AppConfig::Instance().appOptions.cursorDeltaBand || !_view.cursors_shown()
        || viewport == NULL || !viewport->underMouse() || samplerate == 0)
        return;

    // The pair whose span the mouse is in; the narrowest where spans overlap.
    const bool has_hoff = _view.session().is_stopped_status();
    auto &cursor_list = _view.get_cursorList();
    auto i = cursor_list.begin();
    Cursor *pair[2] = {NULL, NULL};
    double x1 = 0, x2 = 0;

    while (i != cursor_list.end()) {
        Cursor *c1 = *i++;
        if (i == cursor_list.end())
            break;
        Cursor *c2 = *i++;

        double a = _view.index2pixel(c1->index(), has_hoff);
        double b = _view.index2pixel(c2->index(), has_hoff);
        if (a > b) {
            std::swap(a, b);
            std::swap(c1, c2);
        }
        if (hover.x() < a || hover.x() > b || a == b)
            continue;
        if (pair[0] == NULL || b - a < x2 - x1) {
            pair[0] = c1;
            pair[1] = c2;
            x1 = a;
            x2 = b;
        }
    }

    if (pair[0] == NULL)
        return;

    const uint64_t i1 = pair[0]->index();
    const uint64_t i2 = pair[1]->index();
    const int64_t delta = (i2 > i1) ? (int64_t)(i2 - i1) : (int64_t)(i1 - i2);
    if (delta == 0)
        return;

    // Named after the pair, lower number first.
    const int o1 = min(pair[0]->order(), pair[1]->order());
    const int o2 = max(pair[0]->order(), pair[1]->order());
    QString time = format_real_time(delta, samplerate);
    if (time.startsWith('+'))
        time.remove(0, 1);
    const QString text = QString("%1-%2: %3t %4  (%5)")
                             .arg(o1).arg(o2)
                             .arg(QChar(0x0394)) // Greek capital delta
                             .arg(time)
                             .arg(format_real_freq(delta, samplerate));

    // As tall as a cursor label, at the same height.
    const QFontMetrics fm = p.fontMetrics();
    const int box_w = fm.boundingRect(text).width() + 2 * View::LabelPadding.width() + 4;
    const int box_h = fm.height() + 2 * View::LabelPadding.height();
    const int top = height() - box_h - Cursor::Offset - Cursor::ArrowSize;

    // Between the two labels, in the free stretch closest to the middle of
    // the span's visible part; otherwise beside the pair, right or left. A
    // place that covers no other cursor's label comes first.
    bool visible;
    const QRect r1 = pair[0]->get_label_rect(rect(), visible, has_hoff);
    const double left_edge = visible ? max((double)r1.right(), x1) : x1;
    const double left_outer = visible ? min((double)r1.left(), x1) : x1;
    const QRect r2 = pair[1]->get_label_rect(rect(), visible, has_hoff);
    const double right_edge = visible ? min((double)r2.left(), x2) : x2;
    const double right_outer = visible ? max((double)r2.right(), x2) : x2;

    const double in_left = max(left_edge + Gap, 2.0);
    const double in_right = min(right_edge - Gap, (double)width() - 2);

    // The other labels, as spans along the ruler, sorted.
    std::vector<std::pair<double, double>> others;
    for (auto c : cursor_list) {
        if (c == pair[0] || c == pair[1])
            continue;
        const QRect r = c->get_label_rect(rect(), visible, has_hoff);
        if (visible)
            others.push_back(std::make_pair((double)r.left() - Gap, (double)r.right() + Gap));
    }
    std::sort(others.begin(), others.end());

    auto covers = [&](double l) {
        for (auto &o : others) {
            if (l < o.second && l + box_w > o.first)
                return true;
        }
        return false;
    };

    double left = -1;

    if (in_right - in_left >= box_w) {
        // The stretches between the other labels inside the span.
        const double centre = (in_left + in_right) / 2;
        double best = -1;
        double start = in_left;
        for (size_t k = 0; k <= others.size(); k++) {
            const double end = (k < others.size()) ? min(others[k].first, in_right) : in_right;
            if (end - start >= box_w) {
                const double l = max(start, min(centre - box_w / 2.0, end - box_w));
                if (best < 0 || fabs(l + box_w / 2.0 - centre) < fabs(best + box_w / 2.0 - centre))
                    best = l;
            }
            if (k < others.size())
                start = max(start, others[k].second);
        }
        left = best;
    }

    if (left < 0) {
        const double sides[2] = {right_outer + Gap, left_outer - Gap - box_w};
        for (int k = 0; k < 2 && left < 0; k++) {
            if (sides[k] >= 2 && sides[k] + box_w <= width() - 2 && !covers(sides[k]))
                left = sides[k];
        }
    }

    // Nowhere free: between the labels if it fits there, else beside them,
    // else in the middle of the span.
    if (left < 0 && in_right - in_left >= box_w)
        left = (in_left + in_right - box_w) / 2;
    if (left < 0 && right_outer + Gap + box_w <= width() - 2)
        left = right_outer + Gap;
    if (left < 0 && left_outer - Gap - box_w >= 2)
        left = left_outer - Gap - box_w;
    if (left < 0)
        left = max(2.0, min((x1 + x2 - box_w) / 2, (double)width() - box_w - 2));

    const QRectF box(floor(left) + 0.5, top + 0.5, box_w, box_h);

    // In the colour of the pair's band.
    QColor edge = GetColorByCursorOrder(o1);
    edge.setAlpha(255);
    QColor fill = palette().color(backgroundRole());
    fill.setAlpha(235);
    QColor fore = palette().color(foregroundRole());

    p.save();
    p.setPen(QPen(edge, 1.5));
    p.setBrush(fill);
    p.drawRoundedRect(box, 4, 4);
    p.setPen(fore);
    p.drawText(box, Qt::AlignCenter, text);
    p.restore();
}

double Ruler::get_min_period()
{
    return _min_period / MinPeriodScale;
}

} // namespace view
} // namespace pv
