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


#ifndef DSVIEW_PV_VIEW_RULER_H
#define DSVIEW_PV_VIEW_RULER_H

#include <QWidget>
#include <stdint.h>

#define CURSOR_HSB_COLOR_TABLE_LENGTH   22

namespace pv {
namespace view {

class TimeMarker;
class Cursor;
class View;

//the rule panel on the top
//created by View
class Ruler : public QWidget
{
	Q_OBJECT

private:
	static const int MinorTickSubdivision;
	static const int ScaleUnits[3];
    static const int MinPeriodScale;
	static const QString SIPrefixes[9];
    static const QString FreqPrefixes[9];
	static const int FirstSIPrefixPower;
    static const int pricision;
	static const int HoverArrowSize;
    static const int CursorSelWidth;

    static const int CursorHsbColorTable[CURSOR_HSB_COLOR_TABLE_LENGTH];

public:
    static QColor GetColorByCursorOrder(int order);

    // Black or white, whichever reads better on fill drawn over background.
    static QColor GetTextColorOn(const QColor &fill, const QColor &background);

public:
	Ruler(View &parent);

    // With sign, a positive value gets a '+': an offset, such as a time
    // from the trigger. Without, a position from the capture start.
    static QString format_time(double t, int prefix,
        unsigned precision = pricision, bool sign = true);
    static QString format_freq(double period, unsigned int precision = pricision);
    QString format_time(double t);
    static QString format_real_time(int64_t delta_index, uint64_t sample_rate,
                                    bool sign = true);
    static QString format_real_freq(int64_t delta_index, uint64_t sample_rate);
    static QString format_samples(int64_t delta_index, bool sign = true);

    TimeMarker* get_grabbed_cursor();
    void set_grabbed_cursor(TimeMarker* grabbed_marker);
    void rel_grabbed_cursor();

    double get_min_period();

private:
	void paintEvent(QPaintEvent *event);

	void mouseMoveEvent(QMouseEvent *e);
    void mousePressEvent(QMouseEvent *event);
    void mouseReleaseEvent(QMouseEvent *event);
    void leaveEvent(QEvent *);

private:
    void draw_logic_tick_mark(QPainter &p);
    void draw_osc_tick_mark(QPainter &p);
	/**
	 * Draw a hover arrow under the cursor position.
	 */
	void draw_hover_mark(QPainter &p);

    /**
     * Logic mode, cursor pair bands on: while the mouse is over the waveform
     * between a pair of cursors (1-2, 3-4, ...), the time between them in a
     * box between their labels, or beside them where it doesn't fit.
     */
    void draw_cursor_delta(QPainter &p);

    void draw_cursor_sel(QPainter &p);

    /**
     * Draws the cursor labels. Labels that would overlap are drawn compact
     * (the cursor number only); the one under the mouse or being dragged is
     * drawn in full, on top.
     */
    void paint_cursor_labels(QPainter &p, unsigned int prefix, bool has_hoff, bool show_samples);

    int in_cursor_sel_rect(QPointF pos);

    // The boxes of the cursor selection after the first: the numbered
    // cursors, then, in the right-click (go to) selection, the search and
    // trigger cursors that are shown.
    int cursor_sel_count();

    // The cursor whose label is at pos, or NULL.
    Cursor* cursor_label_at(const QPoint &pos);

    QRectF get_cursor_sel_rect(int index);

private slots:
	void hover_point_changed();

private:
	View &_view;

    bool _cursor_sel_visible;
    bool _cursor_go_visible;
    int _cursor_sel_x;

	TimeMarker *_grabbed_marker;
    Cursor *_front_label; // the label drawn in full on top; only compared, never dereferenced

    double _min_period;

    unsigned int _cur_prefix;
    bool _hitCursor;
    bool _curs_moved;
};

} // namespace view
} // namespace pv

#endif // DSVIEW_PV_VIEW_RULER_H
