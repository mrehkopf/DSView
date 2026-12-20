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

#include "header.h" 
  
#include <QColorDialog>
#include <QInputDialog>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QRect>
#include <QStyleOption>
#include <QApplication>
#include <assert.h>
#include <algorithm>
#include <QFont>
#include <QScrollBar>
#include <QKeyEvent>
#include <QFocusEvent>
#include <QHelpEvent>
#include <QToolTip>

#include "view.h"
#include "trace.h"
#include "dsosignal.h"
#include "logicsignal.h"
#include "analogsignal.h"
#include "groupsignal.h"
#include "decodetrace.h"
#include "../sigsession.h"
#include "../dsvdef.h"
#include "../ui/langresource.h"
#include "../appcontrol.h"
#include "../config/appconfig.h"
#include "../ui/fn.h"
#include "../log.h"
 
using namespace std;

namespace pv {
namespace view {

Header::Header(View &parent) :
	QWidget(&parent),
    _view(parent)
{
    _moveFlag = false;
    _colorFlag = false;
    _nameFlag = false;
    _context_trace = NULL;
    _mouse_is_down = false;
    _key_channel = -1;

    // Reached with Tab only: a click on a trigger glyph keeps the keyboard
    // shortcuts (F, R, ...) of the main window working.
    setFocusPolicy(Qt::TabFocus);
    
    nameEdit = new PopupLineEdit(this);
    nameEdit->setFixedWidth(100);
    nameEdit->hide();
    nameEdit->set_instant_mode(true);

	setMouseTracking(true);

    connect(nameEdit, SIGNAL(editingFinished()),
            this, SLOT(on_action_set_name_triggered()));


    ADD_UI(this);
}

Header::~Header()
{
    REMOVE_UI(this);
}

void Header::retranslateUi()
{
    setAccessibleName(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_HEADER_NAME), "Channels"));
    setAccessibleDescription(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_HEADER_KEYS),
        "Up and Down choose a channel. Set its trigger with R (rising edge), 1 (high), "
        "F (falling edge), 0 (low) or C (rising or falling edge); X clears it."));
    update();
}


int Header::get_nameEditWidth()
{ 
    if (nameEdit->hasFocus())
        return nameEdit->width();
    else
        return 0;
}

// Traces are deleted when the session rebuilds them, for example after a
// device option or stacking change, while the trace whose name was edited
// last could still be remembered here
pv::view::Trace* Header::live_context_trace()
{
    if (_context_trace == NULL)
        return NULL;

    std::vector<Trace*> traces;
    _view.get_traces(ALL_VIEW, traces);
    for (auto t : traces){
        if (t == _context_trace)
            return t;
    }

    _context_trace = NULL;
    return NULL;
}

pv::view::Trace* Header::get_mTrace(int &action, const QPoint &pt)
{
    const int w = width();
    std::vector<Trace*> traces;
    _view.get_traces(ALL_VIEW, traces);

    for(auto t : traces)
    {
        if ((action = t->pt_in_rect(t->get_y(), w, pt)))
            return t;
    }

    return NULL;
}

void Header::paintEvent(QPaintEvent*)
{ 
    using pv::view::Trace;

    QStyleOption o;
    o.initFrom(this);
    QPainter painter(this);
    if(AppConfig::Instance().appOptions.antialias) {
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setRenderHint(QPainter::TextAntialiasing);
    }
    style()->drawPrimitive(QStyle::PE_Widget, &o, &painter, this);

	const int w = width();
    std::vector<Trace*> traces;
    _view.get_traces(ALL_VIEW, traces);

    const bool dragging = !_drag_traces.empty();
    QColor fore(QWidget::palette().color(QWidget::foregroundRole()));
    fore.setAlpha(View::ForeAlpha);
 
    QFont font(painter.font());
    float fSize = AppConfig::Instance().GetTraceFontSize();
    // Grow channel-label text together with the trace height (logic mode).
    fSize *= _view.get_trace_font_scale();
    font.setPointSizeF(fSize);
    painter.setFont(font);

    for(auto t : traces)
	{
        t->paint_label(painter, w, dragging ? QPoint(-1, -1) : _mouse_point, fore);
	}

    // Keyboard focus: a frame around the channel the keys act on.
    if (hasFocus()) {
        if (LogicSignal *signal = keyboard_signal(keyboard_signals())) {
            const int half = signal->get_totalHeight() / 2;
            painter.setPen(QPen(palette().color(QPalette::Highlight), 2));
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(QRectF(1, signal->get_y() - half + 1, w - 2, 2 * half - 2), 2, 2);
        }
    }

	painter.end();
}

std::vector<LogicSignal*> Header::keyboard_signals()
{
    std::vector<LogicSignal*> signals_;
    std::vector<Trace*> traces;
    _view.get_traces(ALL_VIEW, traces);
    for (auto t : traces) {
        if (t->signal_type() == SR_CHANNEL_LOGIC)
            signals_.push_back(static_cast<LogicSignal*>(t));
    }
    std::stable_sort(signals_.begin(), signals_.end(),
        [](LogicSignal *a, LogicSignal *b) { return a->get_y() < b->get_y(); });
    return signals_;
}

LogicSignal *Header::keyboard_signal(const std::vector<LogicSignal*> &signals_)
{
    for (auto s : signals_) {
        if (s->get_index() == _key_channel)
            return s;
    }
    return NULL;
}

void Header::ensure_visible(LogicSignal *signal)
{
    QScrollBar *bar = _view.verticalScrollBar();
    const int half = signal->get_totalHeight() / 2;
    const int top = signal->get_y() - half;
    const int bottom = signal->get_y() + half;
    if (top < 0)
        bar->setValue(bar->value() + top);
    else if (bottom > height())
        bar->setValue(bar->value() + bottom - height());
}

void Header::keyPressEvent(QKeyEvent *event)
{
    const auto signals_ = keyboard_signals();
    if (signals_.empty() ||
        (event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))) {
        QWidget::keyPressEvent(event);
        return;
    }

    LogicSignal *current = keyboard_signal(signals_);
    int pos = -1;
    for (size_t i = 0; i < signals_.size(); i++) {
        if (signals_[i] == current)
            pos = (int)i;
    }
    const int last = (int)signals_.size() - 1;

    // The same letters as the advanced trigger's patterns.
    int trig = -1;
    switch (event->key()) {
    case Qt::Key_Up:     pos = pos < 0 ? last : std::max(0, pos - 1); break;
    case Qt::Key_Down:   pos = pos < 0 ? 0 : std::min(last, pos + 1); break;
    case Qt::Key_Home:   pos = 0; break;
    case Qt::Key_End:    pos = last; break;
    case Qt::Key_R:      trig = LogicSignal::POSTRIG; break;
    case Qt::Key_F:      trig = LogicSignal::NEGTRIG; break;
    case Qt::Key_1:      trig = LogicSignal::HIGTRIG; break;
    case Qt::Key_0:      trig = LogicSignal::LOWTRIG; break;
    case Qt::Key_C:      trig = LogicSignal::EDGTRIG; break;
    case Qt::Key_X:
    case Qt::Key_Delete:
    case Qt::Key_Backspace:
                         trig = LogicSignal::NONTRIG; break;
    default:
        QWidget::keyPressEvent(event);
        return;
    }

    if (trig >= 0) {
        // As with the mouse: not while capturing, and only for the simple
        // trigger. Otherwise the main window's shortcuts get the key.
        SigSession &session = _view.session();
        if (session.is_working() || session.is_adv_trigger()) {
            QWidget::keyPressEvent(event);
            return;
        }
        if (pos < 0)
            pos = 0;
        signals_[pos]->set_trig(trig);
    }

    _key_channel = signals_[pos]->get_index();
    ensure_visible(signals_[pos]);
    update_accessible_name();
    update();
    event->accept();
}

void Header::update_accessible_name()
{
    // Screen readers announce the focused widget's name when it changes: the
    // channel the keys act on and its trigger, "/WR, trigger: Falling edge".
    QString name = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_HEADER_NAME), "Channels");
    if (LogicSignal *s = keyboard_signal(keyboard_signals())) {
        const QStringList legend = QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SERIAL_NOTE_LABEL),
            "X: Don't care\n0: Low level\n1: High level\nR: Rising edge\nF: Falling edge\nC: Rising or falling edge"))
            .split(QLatin1Char('\n'));
        const int trig = s->get_trig();
        const int line = trig == LogicSignal::POSTRIG ? 3 : trig == LogicSignal::HIGTRIG ? 2 :
                         trig == LogicSignal::NEGTRIG ? 4 : trig == LogicSignal::LOWTRIG ? 1 :
                         trig == LogicSignal::EDGTRIG ? 5 : 0;
        QString meaning = line < legend.size() ? legend.at(line) : QString();
        meaning = meaning.mid(meaning.indexOf(QLatin1Char(':')) + 1).trimmed();
        name = s->trigger_options_enabled() ?
            QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_HEADER_CHANNEL), "%1, trigger: %2")).arg(s->get_name(), meaning) :
            QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_HEADER_CHANNEL_NO_TRIGGER), "%1, can't trigger")).arg(s->get_name());
    }
    if (name != accessibleName())
        setAccessibleName(name);
}

bool Header::event(QEvent *event)
{
    if (event->type() != QEvent::ToolTip)
        return QWidget::event(event);

    // The trigger glyphs name their condition and key, in the trigger dock's
    // legend wording ("R: Rising edge").
    const auto help = static_cast<QHelpEvent *>(event);
    const QStringList legend = QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SERIAL_NOTE_LABEL),
        "X: Don't care\n0: Low level\n1: High level\nR: Rising edge\nF: Falling edge\nC: Rising or falling edge"))
        .split(QLatin1Char('\n'));
    const struct { LogicSignal::LogicSetRegions region; int line; } glyphs[] = {
        {LogicSignal::POSTRIG, 3}, {LogicSignal::HIGTRIG, 2}, {LogicSignal::NEGTRIG, 4},
        {LogicSignal::LOWTRIG, 1}, {LogicSignal::EDGTRIG, 5},
    };
    for (auto s : keyboard_signals()) {
        for (const auto &g : glyphs) {
            if (g.line < legend.size() &&
                s->get_rect(g.region, s->get_y(), width()).contains(help->pos())) {
                // A secondary analyzer's buttons are greyed: say why.
                QToolTip::showText(help->globalPos(), s->trigger_options_enabled() ? legend.at(g.line) :
                    QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_HEADER_NO_TRIGGER), "Only A1, the master analyzer, can trigger.")), this);
                return true;
            }
        }
    }
    QToolTip::hideText();
    event->ignore();
    return true;
}

void Header::focusInEvent(QFocusEvent *event)
{
    // Start on the topmost channel in view, so the frame shows at once.
    const auto signals_ = keyboard_signals();
    if (!keyboard_signal(signals_)) {
        for (auto s : signals_) {
            if (s->get_y() - s->get_totalHeight() / 2 >= 0) {
                _key_channel = s->get_index();
                break;
            }
        }
    }
    update_accessible_name();
    update();
    QWidget::focusInEvent(event);
}

void Header::focusOutEvent(QFocusEvent *event)
{
    update();
    QWidget::focusOutEvent(event);
}

void Header::mouseDoubleClickEvent(QMouseEvent *event)
{
    assert(event);

    std::vector<Trace*> traces;

    _view.get_traces(ALL_VIEW, traces);

    if (event->button() & Qt::LeftButton) {
        _mouse_down_point = event->pos();

        // Save the offsets of any Traces which will be dragged
        for(auto t : traces){
            if (t->selected())
                _drag_traces.push_back(
                    make_pair(t, t->get_v_offset()));
        }

        // Select the Trace if it has been clicked
        for(auto t : traces){
            if (t->mouse_double_click(width(), event->pos()))
                break;
        }
    }

}

void Header::mousePressEvent(QMouseEvent *event)
{
	assert(event);

    _mouse_is_down = true;

    std::vector<Trace*> traces;
    _view.get_traces(ALL_VIEW, traces);
    int action;

    const bool instant = _view.session().is_instant();
    if (instant && _view.session().is_running_status()) {
        return;
    }

	if (event->button() & Qt::LeftButton) {
		_mouse_down_point = event->pos();

        // Save the offsets of any Traces which will be dragged
        for(auto t : traces){
            if (t->selected())
                _drag_traces.push_back(
                    make_pair(t, t->get_v_offset()));
        }

        // Select the Trace if it has been clicked
        const auto mTrace = get_mTrace(action, event->pos());
        if (action == Trace::COLOR && mTrace) {
            _colorFlag = true;
        }
        else if (action == Trace::NAME && mTrace) {
            _nameFlag = true;
        }
        else if (action == Trace::LABEL && mTrace) {
            mTrace->select(true);

            if (~QApplication::keyboardModifiers() & Qt::ControlModifier)
                _drag_traces.clear();
            
            _drag_traces.push_back(make_pair(mTrace, mTrace->get_zero_vpos()));
            mTrace->set_old_v_offset(mTrace->get_v_offset());
        }

        for(auto t : traces){
            if (t->signal_type() == SR_CHANNEL_LOGIC && _view.session().is_working()){
                // Disable set trigger from left pannel when capturing.
                break;
            }
            if (t->mouse_press(width(), event->pos()))
                break;
        }

        if (~QApplication::keyboardModifiers() & Qt::ControlModifier) {
            // Unselect all other Traces because the Ctrl is not
            // pressed
            for(auto t : traces){
                if (t != mTrace)
                    t->select(false);
            }
        }
        update();
    }
}

void Header::mouseReleaseEvent(QMouseEvent *event)
{
	assert(event);

    _mouse_is_down = false;

    // judge for color / name / trigger / move
    int action;
    const auto mTrace = get_mTrace(action, event->pos());

    if (mTrace){
        if (action == Trace::COLOR && _colorFlag) {
            _context_trace = mTrace;
            changeColor(event);
            _view.set_all_update(true);
        }
        else if (action == Trace::NAME && _nameFlag) {
            _context_trace = mTrace;
            changeName(event);
        }
    }

    // Make view index by Y value;
    int mode = _view.session().get_device()->get_work_mode();    
    if (_moveFlag && mode == LOGIC)
    {
        std::vector<Trace*> traces;

        for (auto s : _view.session().get_decode_signals()){
            traces.push_back(s);
        }

        for (auto s : _view.session().get_signals()){
            traces.push_back(s);
        }
    
        sort(traces.begin(), traces.end(), View::compare_trace_y);

        int index = 0;
        for (auto t : traces){
            t->set_view_index(index++);
        }
    }

    if (_moveFlag) {
        _drag_traces.clear();
        _view.signals_changed(mTrace);
        _view.set_all_update(true);

        std::vector<Trace*> traces;
        _view.get_traces(ALL_VIEW, traces);

        for(auto t : traces){
            t->select(false);
        }            
    }

    _colorFlag = false;
    _nameFlag = false;
    _moveFlag = false;

    _view.normalize_layout();
}

void Header::wheelEvent(QWheelEvent *event)
{
    assert(event);

    int x = 0;
    int y = 0;
    int delta = 0;
    bool isVertical = true;
    QPoint pos;
    (void)x;
    (void)y;
     
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    x = (int)event->position().x();
    y = (int)event->position().y();    
    int anglex = event->angleDelta().x();
    int angley = event->angleDelta().y();

    pos.setX(x);
    pos.setY(y);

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
    pos = event->pos(); 
#endif

    if (isVertical)
    {
        std::vector<Trace*> traces;
        _view.get_traces(ALL_VIEW, traces);
        // Vertical scrolling
        double shift = 0;

        // The dials the traces expose react in whole steps only, so the raw
        // delta has to be turned into whole wheel detents first - high
        // resolution wheels report a fraction of a detent per event and would
        // otherwise always be rounded down to zero.
#ifdef Q_OS_DARWIN
        static bool active = true;
        static int64_t last_time;
        if (event->source() == Qt::MouseEventSynthesizedBySystem)
        {
            if (active)
            {
                last_time = QDateTime::currentMSecsSinceEpoch();
                shift = delta > 1.5 ? -1 : delta < -1.5 ? 1 : 0;
            }
            int64_t cur_time = QDateTime::currentMSecsSinceEpoch();
            if (cur_time - last_time > 100)
                active = true;
            else
                active = false;

            if (shift == 0)
                _wheel_accum.reset();
        }
        else
        {
            shift = -_wheel_accum.take(delta);
        }
#else
        shift = _wheel_accum.take(delta);
#endif

        if (shift != 0)
        {
            for (auto t : traces)
            {
                if (t->mouse_wheel(width(), pos, shift))
                    break;
            }
        }
        _view.scroll_v_by_wheel(delta);
        update();
    }
}

void Header::changeName(QMouseEvent *event)
{
    if (_context_trace != NULL
        && _context_trace->get_type() != SR_CHANNEL_DSO
        && event->button() == Qt::LeftButton) 
    {
        header_resize();
        QFont font = this->font();
        float fsize = AppConfig::Instance().GetTraceFontSize();
        // Match the scaled label font used when painting the channel name.
        fsize *= _context_trace->get_label_scale();
        font.setPointSizeF(fsize);
        nameEdit->setFont(font);

        nameEdit->setText(_context_trace->get_name());
        nameEdit->selectAll();
        nameEdit->setFocus();
        nameEdit->show();
        header_updated();
    }
}

void Header::changeColor(QMouseEvent *event)
{
     if (_view.session().is_working() && _view.session().get_device()->get_work_mode() == ANALOG){
        //Disable to select color when working on analog mode.
        return;
    }

    if ((event->button() == Qt::LeftButton)) {
        const QColor new_color = QColorDialog::getColor(_context_trace->get_colour(), this, L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SET_CHANNEL_COLOUR), "Set Channel Colour"));
        Trace *trace = live_context_trace();
        if (new_color.isValid() && trace != NULL)
            trace->set_colour(new_color);
    }

    _context_trace = NULL;
}

void Header::mouseMoveEvent(QMouseEvent *event)
{
	assert(event);

    if (_view.session().is_working() && _view.session().get_device()->get_work_mode() == LOGIC){
        //Disable the hover status of trig button on left pannel.
        return;
    }

	_mouse_point = event->pos();

    // Move the Traces if we are dragging
    if (!_drag_traces.empty()) {
		const int delta = event->pos().y() - _mouse_down_point.y();

        for (auto i = _drag_traces.begin(); i != _drag_traces.end(); i++) {
            const auto t = (*i).first;
			if (t) {
                int y = (*i).second + delta;
                if (t->get_type() == SR_CHANNEL_DSO) {
                    DsoSignal *dsoSig = NULL;
                    if ((dsoSig = dynamic_cast<DsoSignal*>(t))) {
                        dsoSig->set_zero_vpos(y);
                        _moveFlag = true;
                        traces_moved();
                    }
                } else if (t->get_type() == SR_CHANNEL_MATH) {
                    MathTrace *mathTrace = NULL;
                    if ((mathTrace = dynamic_cast<MathTrace*>(t))) {
                       mathTrace->set_zero_vpos(y);
                       _moveFlag = true;
                       traces_moved();
                    }
                 } else if (t->get_type() == SR_CHANNEL_ANALOG) {
                    AnalogSignal *analogSig = NULL;
                    if ((analogSig = dynamic_cast<AnalogSignal*>(t))) {
                        analogSig->set_zero_vpos(y);
                        _moveFlag = true;
                        traces_moved();
                    }
                } else {
                    if (~QApplication::keyboardModifiers() & Qt::ControlModifier) {
                        const int y_snap =
                            ((y + View::SignalSnapGridSize / 2) /
                                View::SignalSnapGridSize) *
                                View::SignalSnapGridSize;
                        if (y_snap != t->get_v_offset()) {
                            _moveFlag = true;
                            t->set_v_offset(y_snap);
                        }
                    }
                }
			}
		}
	}
	update();
}

void Header::leaveEvent(QEvent*)
{
	_mouse_point = QPoint(-1, -1);
	update();
}

void Header::contextMenuEvent(QContextMenuEvent *event)
{
    (void)event;

    int action;

    const auto t = get_mTrace(action, _mouse_point);

    if (!t || !t->selected() || action != Trace::LABEL)
        return;
}

void Header::on_action_set_name_triggered()
{
    auto context_Trace = live_context_trace();
    if (!context_Trace){
        nameEdit->hide();
		return;
    }

    if (nameEdit->isModified()) {
        QString v = nameEdit->text().trimmed();
        if (v == "")
            v = QString::number(context_Trace->get_index());
        
        _view.session().set_trace_name(context_Trace, v);
    }

    nameEdit->hide();
    _context_trace = NULL;
    header_updated();
}

void Header::header_resize()
{
    Trace *trace = live_context_trace();
    if (trace) {
        const int y = trace->get_y();
        nameEdit->move(QPoint(trace->get_leftWidth(), y - nameEdit->height() / 2));
    }
}

void Header::UpdateLanguage()
{
    retranslateUi();
}

void Header::UpdateTheme()
{
    retranslateUi();
}

void Header::UpdateFont()
{
}


} // namespace view
} // namespace pv
