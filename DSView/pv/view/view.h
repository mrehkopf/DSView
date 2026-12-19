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


#ifndef DSVIEW_PV_VIEW_VIEW_H
#define DSVIEW_PV_VIEW_VIEW_H

#include <stdint.h>
#include <set>
#include <vector>
   
#include <QScrollArea>
#include <QSizeF>
#include <QDateTime>
#include <QSplitter>
#include <QVBoxLayout>
#include <QTimer>

 
#include "../toolbars/samplingbar.h"
#include "../data/signaldata.h"
#include "../view/viewport.h"
#include "cursor.h"
#include "xcursor.h"
#include "signal.h"
#include "viewstatus.h"
#include "../dsvdef.h" 
#include "../interface/icallbacks.h"
#include "../ui/uimanager.h"
#include "wheelaccumulator.h"

class DeviceAgent;

namespace pv {

namespace toolbars {
    class SamplingBar;
}

namespace dialogs {
    class Calibration;
    class Lissajous;
}

class SigSession;

namespace view {

class Header;
class DevMode;
class Ruler;
class TimeBar;
class Trace;
class Viewport;
class LissajousFigure;

// A cursor with a letter instead of a number: the search cursor (S) or the
// trigger cursor (T).
struct MarkerCursor
{
    Cursor  *cursor;
    QChar   label;
};

//created by MainWindow
class View : public QScrollArea, public IUiWindow
{
	Q_OBJECT

private:
	static const int LabelMarginWidth;
	static const int RulerHeight;

	static const int MaxScrollValue;
    static const int HeightUnit;

public:
    //static const int SignalHeight;
	static const int SignalMargin;         // inter-channel spacing with divider
	static const int SignalMarginCompact;  // original spacing without divider
	static const int SignalSnapGridSize;

	// Effective inter-channel margin: the compact spacing is restored when the
	// logic channel divider line is disabled (see AppConfig::logicChannelDivider).
	static int get_signal_margin();

	static const QColor CursorAreaColour;
	static const QSizeF LabelPadding;
    static const QString Unknown_Str;

    static const int WellSamplesPerPixel = 2048;
    static constexpr double MaxViewRate = 1.0;

    // Bounds for the vertical (trace height) scaling factor.
    static constexpr double MinTraceHeightFactor = 0.5;
    static constexpr double MaxTraceHeightFactor = 20.0;
    static const int MaxPixelsPerSample = 100;

    static const int StatusHeight = 20;
    static const int DsoStatusHeight = 55;
    // Pause after the last small scroll step before snapping to a channel.
    static const int VSnapIdleMs = 200;

    static const int ForeAlpha = 255;
    static const int BackAlpha = 100;
    static const QColor Red;
    // Red as drawn on the canvas for the trigger: lighter where the canvas
    // is too dark for View::Red to stand out.
    static QColor TriggerColour();
    static const QColor Orange;
    static const QColor Blue;
    static const QColor Green;
    static const QColor Purple;
    static const QColor TransparentLightBlue;
    static const QColor TransparentLightRed;
    static const QColor TransparentLightYellow;

public:
    explicit View(SigSession *session, pv::toolbars::SamplingBar *sampling_bar, QWidget *parent = 0);

    ~View();

    // Scroll the time pane vertically by a wheel or touchpad delta. With
    // channel snapping on (logic mode), a step of at least a channel's height
    // lands on the next channel in its direction right away; smaller steps
    // scroll freely and snap once the scrolling has stopped.
    void scroll_v_by_wheel(int delta);
    // Snap the vertical scroll position to the nearest channel now, e.g. when
    // a scroll bar or middle-button drag ends. Does nothing unless channel
    // snapping applies.
    void snap_v_scroll();

	inline SigSession& session(){
        return *_session;
    }

	/**
	 * Returns the view time scale in seconds per pixel.
	 */
	inline double scale(){
        return _scale;
    }

    inline double get_minscale(){
        return _minscale;
    }

    inline double get_maxscale(){
        return _maxscale;
    }

    void auto_set_max_scale();

	/**
     * Returns the pixels offset of the left edge of the view
	 */
    inline int64_t x_offset(){
        return _x_offset;
    }

	/**
     * Returns the pixels offset of the top edge of the view
	 */
    inline int64_t y_offset(){
        return _y_offset;
    }

    /**
     * trigger position fix
     */
    inline double trig_hoff(){
        return _trig_hoff;
    }

    inline void set_trig_hoff(double hoff){
        _trig_hoff = hoff;
    }

    int64_t get_min_offset();
    int64_t get_max_offset();
    int64_t get_logic_lst_data_offset();

    void capture_init();

	void zoom(double steps);
    bool zoom(double steps, int offset);

    /**
     * Scales the vertical size of the traces (logic mode) so signals can
     * use more of the available window height. Positive steps grow the
     * traces, negative steps shrink them. The factor is persisted.
     */
    void vzoom(double steps);

    /**
     * Sets the vertical trace-height scaling factor directly (logic mode).
     * The value is clamped to [MinTraceHeightFactor, MaxTraceHeightFactor]
     * and persisted. Passing 1.0 resets the y-axis zoom to its default.
     */
    void set_trace_height_factor(double factor);

	/**
	 * Sets the scale and offset.
	 * @param scale The new view scale in seconds per pixel.
	 * @param offset The view time offset in seconds.
	 */
    void set_scale_offset(double scale, int64_t offset);
    void set_preScale_preOffset();

    /**
     * The scale before the last set_scale_offset() or zoom(), the one
     * set_preScale_preOffset() returns to.
     */
    inline double get_prescale(){
        return _preScale;
    }

    void get_traces(int type, std::vector<Trace*> &traces);

	/**
	 * Returns true if cursors are displayed. false otherwise.
	 */
	inline bool cursors_shown(){
        return _show_cursors;
    }

    inline bool trig_cursor_shown(){
        return _show_trig_cursor;
    }

    inline bool search_cursor_shown(){
        return _show_search_cursor;
    }

    inline int get_spanY(){
        return _spanY;
    }

    inline int get_signalHeight(){
        return _signalHeight;
    }

    inline double get_trace_height_factor(){
        return _trace_height_factor;
    }

    inline bool get_dso_split_channels(){
        return _dso_split_channels;
    }

    void set_dso_split_channels(bool split);

    /**
     * Scale applied to trace-area text so it grows together with the trace
     * height. Returns the vertical scaling factor in logic mode and 1.0 in
     * every other mode (where trace height is not scaled).
     */
    double get_trace_font_scale();

    int headerWidth();

    // The height above the traces: the ruler, and the time bar when shown.
    int get_top_margin();

    // Logic mode with the time bar option on.
    bool timebar_shown();

    inline Ruler* get_ruler(){
        return _ruler;
    }

	/**
	 * Shows or hides the cursors.
	 */
	void show_cursors(bool show = true);

    inline const QPoint& hover_point(){
        return _hover_point;
    }

	void normalize_layout();

    void show_trig_cursor(bool show = true);

    void show_search_cursor(bool show = true);

    /*
     * cursorList
     */
    std::list<Cursor*>& get_cursorList();

    void add_cursor(QColor color, uint64_t sampleIndex);
    void add_cursor(uint64_t sampleIndex);
    void del_cursor(Cursor* cursor);
    void add_xcursor(double value0, double value1);
    void del_xcursor(XCursor* xcursor);

    void clear_cursors();
    void set_cursor_middle(int index);

    // Scrolls cursor to the middle of the view, keeping the zoom.
    void set_cursor_middle(Cursor *cursor);

    /**
     * Logic mode: the search and trigger cursors that are shown, in that
     * order. The ruler's right-click selection and the measure dock offer
     * them after the numbered cursors, to jump to.
     */
    std::vector<MarkerCursor> marker_cursors();

    inline Cursor* get_trig_cursor(){
        return _trig_cursor;
    }

    Cursor* get_cursor_by_index(int index);

    /**
     * Logic mode: whether the captured data before (or after) cursor c can
     * be deleted now: the capture is over and there is data on that side.
     */
    bool can_delete_data(Cursor *c, bool before);

    /**
     * Deletes the captured data before or after cursor c, once confirmed.
     * Cursors in the deleted part go; the other cursors, the trigger, the
     * decoders and the view move with the data that stays.
     */
    void delete_data(Cursor *c, bool before);

    /**
     * The right-click menu of cursor c (its ruler label or its line),
     * opened at global position pos.
     */
    void show_cursor_menu(Cursor *c, const QPoint &pos);

    inline Cursor* get_search_cursor(){
        return _search_cursor;
    }

    inline bool get_search_hit(){
        return _search_hit;
    }

    void set_search_pos(uint64_t search_pos, bool hit);

    inline uint64_t get_search_pos(){
        return _search_pos;
    }

    void scroll_to_logic_last_data_time();

    /*
     * horizental cursors
     */
    inline bool xcursors_shown(){
        return _show_xcursors;
    }

    inline void show_xcursors(bool show){
        _show_xcursors = show;
    }

    inline std::list<XCursor*>& get_xcursorList(){
        return _xcursorList;
    }
 
    void set_update(Viewport *viewport, bool need_update);
    void set_all_update(bool need_update);

    /**
     * Where the ruler, the cursors' times and the search list count from:
     * the trigger, or with the "Count time from: Capture start" option the
     * first sample. DSO mode always counts from the trigger.
     */
    uint64_t time_origin();
    // Whether they count from the trigger, and so show a sign.
    bool time_from_trigger();

    // from_origin: counted from time_origin().
    int64_t get_cursor_samples(int index, bool from_origin = false);
    QString get_cm_time(int index, bool from_origin = false);
    QString get_cm_delta(int index1, int index2);
    QString get_index_delta(uint64_t start, uint64_t end);

    void on_state_changed(bool stop);

    QRect get_view_rect();
    int get_view_width();
    int get_view_height();
    // How many pixels of the viewport's bottom edge the status/measurement
    // bar paints over. It is not inside the scroll area's viewport, it floats
    // on top of it, so anything drawn there is hidden.
    int get_status_overlap();

    double get_hori_res();

    QString get_measure(QString option);

    void viewport_update();

    void show_captured_progress(bool triggered, int progress);

    bool get_dso_trig_moved();

    inline ViewStatus* get_viewstatus(){
        return _viewbottom;
    }

    /*
     * back paint status
     */
    inline bool back_ready(){
        return _back_ready;
    }

    inline void set_back(bool ready){
        _back_ready = ready;
    }

    /*
     * untils
     */
    double index2pixel(uint64_t index, bool has_hoff = true);
    uint64_t pixel2index(double pixel);

    int get_cursor_index_by_key(uint64_t key);

    void check_calibration();

    void update_view_port();

    inline void update_all_trace_postion(){
        signals_changed(NULL);
    }

    inline Viewport* get_time_view(){
        return _time_viewport;
    }

    void update_font();
    void check_measure();
    bool header_is_draging();

      //IUiWindow
    void UpdateLanguage() override;
    void UpdateTheme() override;
    void UpdateFont() override;

    bool view_is_ready();

signals:
	void hover_point_changed();
    void cursor_update();
    void xcursor_update();
    void cursor_moving();
    void cursor_moved();
    // The search or trigger cursor was shown, hidden or moved. Also sent
    // from the collect thread (frame_began).
    void marker_cursors_changed();
    void measure_updated();
    void prgRate(int progress);
    void resize();
    void auto_trig(int index);   

private:
    static bool compare_trace_v_offsets( const Trace *a, const Trace *b);
    void get_scroll_layout(int64_t &length, int64_t &offset);	
	void update_scroll();
    // Nearest vertical scroll position at which the top edge of the time
    // pane lines up with the start of a trace band, so the topmost trace is
    // never shown sliced. The end of the scroll range is always a stop.
    // With from >= 0, the result never falls back to or behind from, so a
    // step always reaches the next stop in its direction.
    int snap_v_offset(int value, int from = -1);
    bool v_snap_enabled();
    void restore_v_scroll(int old_value, int old_content);
    void update_margins();
    // Gives the scroll bars a style that never makes them overlays, if the
    // current style would (macOS with a trackpad). See view.cpp.
    void keep_scroll_bars_shown();
    bool can_scroll_logic();
    void set_scale(double scale);

    void clear();
    void reconstruct();  
	bool event(QEvent *event) override;
	bool eventFilter(QObject *object, QEvent *event);
	bool viewportEvent(QEvent *e);
	void resizeEvent(QResizeEvent *e);

public:
    static bool compare_trace_view_index(const Trace *a, const Trace *b);

    static bool compare_trace_y(const Trace *a, const Trace *b);

    void signals_changed(const Trace* eventTrace);
 
public slots:
    void reload();
    void set_measure_en(int enable);
  
    void data_updated();
    void update_scale_offset();
    void show_region(uint64_t start, uint64_t end, bool keep);
    // -- calibration
    void hide_calibration();
    void status_clear();
    void repeat_unshow();

    // -- repeat
    void repeat_show();
    // --
    void timebase_changed();
    // --
    void vDial_updated();

    void dso_factor_updated();
    
    // --
    void update_hori_res();

    //
    void header_updated();

    /**
     * Logic mode: scroll the view, keeping the zoom, so that the first sample
     * is at the left edge, the trigger position (the 0 of the time ruler) is
     * in the middle, or the last sample received is at the right edge.
     */
    void scroll_to_begin();
    void scroll_to_trigger();
    void scroll_to_end();

    void receive_trigger(quint64 trig_pos1);

    void receive_end();

    void frame_began();

    void mode_changed();

private slots:

	void h_scroll_value_changed(int value);
	void v_scroll_value_changed(int value);
	void on_v_scroll_released();

	void marker_time_changed();
    void on_traces_moved();   
    void set_trig_pos(int percent);
 
    // calibration for oscilloscope
    void show_calibration();
    // lissajous figure
    void show_lissajous(bool show);
    void on_measure_updated();

    void splitterMoved(int pos, int index);
    void on_calibration_closed();

private:
    void set_trig_cursor_posistion(uint64_t percent);
    void make_cursors_order();

public:
    void show_wait_trigger();
    void set_device();
    void set_receive_len(uint64_t len);
    int  get_body_width();
    int  get_body_height();

private:
	SigSession                  *_session;
    pv::toolbars::SamplingBar   *_sampling_bar;

    // Geometry updates can arrive while these widgets are being constructed.
    QWidget                 *_viewcenter = nullptr;
    ViewStatus              *_viewbottom = nullptr;
    QSplitter               *_vsplitter;
    Viewport                *_time_viewport;
    Viewport                *_fft_viewport = nullptr;
    Viewport                *_active_viewport;
    LissajousFigure         *_lissajous;
    std::list<QWidget *>    _viewport_list;
    std::map<int, int>      _trace_view_map;
	Ruler                   *_ruler;
    TimeBar                 *_timebar;
	Header                  *_header;
    DevMode                 *_devmode;
    

	/// The view time scale in seconds per pixel.
	double      _scale;
    double      _preScale;
    double      _maxscale;
    double      _minscale;

    /// The pixels offset of the left edge of the view
    int64_t     _x_offset;
    int64_t     _y_offset;
    int64_t     _preOffset;
    int         _spanY;
    int         _signalHeight;
    double      _trace_height_factor;

    // Collects sub-detent wheel steps so high-resolution wheels can still
    // advance the (discrete) DSO horizontal knob.
    WheelAccumulator _dso_zoom_accum{1.0};
    bool        _dso_split_channels;
    bool        _updating_scroll;
    // Set on both scroll bars by keep_scroll_bars_shown(), owned by the view.
    QStyle      *_solid_bar_style;
    // Snaps the vertical scroll position once small scroll steps stop.
    QTimer      _v_snap_timer;

    // trigger position fix
    double      _trig_hoff;

	bool        _show_cursors;
    std::list<Cursor*> _logic_cursors;
    std::list<Cursor*> _dso_cursors;
    Cursor      *_trig_cursor;
    bool        _show_trig_cursor;
    Cursor      *_search_cursor;
    bool        _show_search_cursor;
    uint64_t    _search_pos;
    bool        _search_hit;

    bool        _show_xcursors;
    std::list<XCursor*> _xcursorList;

    QPoint      _hover_point;
    dialogs::Calibration *_cali;

    bool        _dso_auto;
    bool        _show_lissajous;
    bool        _back_ready;
    DeviceAgent *_device_agent;
};

} // namespace view
} // namespace pv

#endif // DSVIEW_PV_VIEW_VIEW_H
