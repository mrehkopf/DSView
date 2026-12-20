/*
 * This file is part of the DSView project.
 * DSView is based on PulseView.
 *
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

#include "triggerdock.h"
#include "../sigsession.h"
#include "../dialogs/dsmessagebox.h"
#include "../view/view.h"

#include <QObject>
#include <QGridLayout>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QPainter>
#include <QRegularExpressionValidator>
#include <QSplitter>
#include <QInputMethodEvent>
#include <QApplication>
#include <QFontDatabase>
#include <QSignalBlocker>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QTabBar>
#include <QStackedLayout>
#include <functional>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QToolTip>
#include <QListWidget>
#include <QStyledItemDelegate>
#include <QAbstractButton>
#include <QTimer>
#include <math.h>
#include <algorithm>
#include <libsigrok.h>

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    #include <QRegularExpression>
    #include <QRegularExpressionValidator>
#else
    #include <QRegExp>
    #include <QRegExpValidator>
#endif

#include "../config/appconfig.h"
#include "../deviceagent.h"
#include "../view/logicsignal.h"
#include "../ui/langresource.h"
#include "../log.h"
#include "../data/decode/annotationrestable.h"
#include "../appcontrol.h"
#include "../ui/fn.h"
#include "../logicstackingconfig.h"
#include "../view/ruler.h"
#include "../search/searchquery.h"

namespace pv {
namespace dock {

namespace {
QString bus_text(const char *key, const char *fallback)
{
    return QString::fromUtf8(L_S(STR_PAGE_DLG, key, fallback));
}

// A bus value as the editor shows it: 0x and a digit for every 4 bits.
// A format whose spaces don't break a line ("A = 0xFF33", "Stage 2").
QString unbroken(QString format)
{
    return format.replace(QLatin1Char(' '), QChar(0x00A0));
}

QString bus_hex(quint64 value, int bits)
{
    return QStringLiteral("0x") + QString::number(value, 16).toUpper()
        .rightJustified((bits + 3) / 4, QLatin1Char('0'));
}

const QString AllDontCare = QStringLiteral("X X X X X X X X X X X X X X X X");

// "X: Don't care" -> "X:" and "Don't care"; a line without a colon is
// all meaning.
void split_legend_line(const QString &line, QString &code, QString &meaning)
{
    int colon = line.indexOf(QLatin1Char(':'));
    const int wide = line.indexOf(QChar(0xFF1A));
    if (colon < 0 || (wide >= 0 && wide < colon))
        colon = wide;
    if (colon < 0) {
        code.clear();
        meaning = line.trimmed();
        return;
    }
    code = line.left(colon + 1);
    meaning = line.mid(colon + 1).trimmed();
}

// The channels with a condition, without the don't-care ones.
trigger::ChannelPattern conditions_only(const trigger::ChannelPattern &pattern)
{
    trigger::ChannelPattern result;
    for (auto it = pattern.cbegin(); it != pattern.cend(); ++it) {
        if (QStringLiteral("01RFC").contains(it.value()))
            result.insert(it.key(), it.value());
    }
    return result;
}
}

namespace {
// The stage and serial editors' layout: as wide as the wider one, so
// switching between them doesn't resize the dock, but only as tall as the
// one shown. A plain QStackedLayout takes the tallest page (a layout's own
// height for a width is what its parent asks, not the widget's), and the
// QTabWidget used before also counted its hidden tab bar: both editors'
// frames had empty room at the bottom.
class PageLayout : public QStackedLayout
{
public:
    QSize sizeHint() const override { return fit(&QWidget::sizeHint); }
    QSize minimumSize() const override { return fit(&QWidget::minimumSizeHint); }
    bool hasHeightForWidth() const override
    {
        return currentWidget() && currentWidget()->hasHeightForWidth();
    }
    int heightForWidth(int width) const override
    {
        return currentWidget() ? currentWidget()->heightForWidth(width) : -1;
    }

private:
    QSize fit(QSize (QWidget::*hint)() const) const
    {
        QSize size(0, 0);
        for (int i = 0; i < count(); i++)
            size.setWidth(std::max(size.width(), (widget(i)->*hint)().width()));
        if (currentWidget())
            size.setHeight((currentWidget()->*hint)().height());
        return size;
    }
};

// One pattern's condition for one channel: the channel header's five
// buttons (rising edge, high, falling edge, low, either edge) as one
// focusable widget, none selected meaning don't care. R, 1, F, 0, C and X set
// it as on the channel headers, and the arrow keys move between cells.
class CodeCell : public QWidget
{
public:
    explicit CodeCell(QWidget *parent) : QWidget(parent)
    {
        setFocusPolicy(Qt::ClickFocus);
        setMouseTracking(true);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    }
    // The codes of the five buttons, in the channel header's order.
    static QString codes() { return QStringLiteral("R1F0C"); }

    QChar code() const { return _code; }
    void set_code(QChar code)
    {
        if (code == _code)
            return;
        _code = code;
        update();
        update_name();
    }
    // The row's and column's names and the legend lines ("R: Rising edge"),
    // for the accessible name and the tooltips.
    void set_names(const QString &row, const QString &column, const QStringList &legend)
    {
        _row = row;
        _column = column;
        _legend = legend;
        update_name();
    }

    std::function<void(QChar)> on_set;
    std::function<void(int, int)> on_move;

    QSize sizeHint() const override
    {
        const int b = box();
        return QSize(5 * b + 4 * Gap + 2 * Margin, b + 2 * Margin);
    }
    QSize minimumSizeHint() const override { return sizeHint(); }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QPalette pal = palette();
        const bool enabled = isEnabled();
        const QColor text = pal.color(enabled ? QPalette::Active : QPalette::Disabled, QPalette::WindowText);
        const QColor accent = pal.color(QPalette::Active, QPalette::Highlight);
        QColor edge = text;
        edge.setAlphaF(0.35);
        const double scale = box() / 20.0;
        static const int types[] = {view::LogicSignal::POSTRIG, view::LogicSignal::HIGTRIG,
            view::LogicSignal::NEGTRIG, view::LogicSignal::LOWTRIG, view::LogicSignal::EDGTRIG};
        for (int i = 0; i < 5; i++) {
            const QRectF r = box_rect(i);
            const bool selected = _code == codes().at(i);
            p.setPen(QPen(enabled && i == _hover ? accent : edge, 1));
            p.setBrush(selected ? (enabled ? accent : edge) : QBrush(Qt::NoBrush));
            p.drawRoundedRect(r, 2, 2);
            p.setPen(QPen(selected ? pal.color(QPalette::Active, QPalette::HighlightedText) : text,
                          std::max(1.5, 2 * scale)));
            view::LogicSignal::paint_trigger_glyph(p, r, types[i], scale);
        }
        if (hasFocus()) {
            p.setPen(QPen(accent, 2));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), 3, 3);
        }
    }
    void mousePressEvent(QMouseEvent *event) override
    {
        const int i = hit(event->pos());
        if (event->button() != Qt::LeftButton || i < 0 || !on_set)
            return QWidget::mousePressEvent(event);
        setFocus(Qt::MouseFocusReason);
        // The selected button again clears it, as on the channel headers.
        const QChar code = codes().at(i);
        on_set(_code == code ? QLatin1Char('X') : code);
    }
    void mouseMoveEvent(QMouseEvent *event) override
    {
        const int i = hit(event->pos());
        if (i != _hover) {
            _hover = i;
            update();
        }
    }
    void leaveEvent(QEvent *) override
    {
        _hover = -1;
        update();
    }
    void keyPressEvent(QKeyEvent *event) override
    {
        const QString key = event->text().toUpper();
        if (key.size() == 1 && QStringLiteral("R1F0CX").contains(key.at(0)) && on_set) {
            on_set(key.at(0));
            return;
        }
        if (on_move) {
            switch (event->key()) {
            case Qt::Key_Left: on_move(0, -1); return;
            case Qt::Key_Right: on_move(0, 1); return;
            case Qt::Key_Up: on_move(-1, 0); return;
            case Qt::Key_Down: on_move(1, 0); return;
            default: break;
            }
        }
        QWidget::keyPressEvent(event);
    }
    void focusInEvent(QFocusEvent *event) override
    {
        update();
        // The arrow keys move through up to 32 rows: keep the cell in view.
        for (QWidget *p = parentWidget(); p; p = p->parentWidget()) {
            if (auto area = qobject_cast<QScrollArea *>(p)) {
                area->ensureWidgetVisible(this, 0, height());
                break;
            }
        }
        QWidget::focusInEvent(event);
    }
    void focusOutEvent(QFocusEvent *event) override
    {
        update();
        QWidget::focusOutEvent(event);
    }
    bool event(QEvent *event) override
    {
        // Each button's tooltip is its legend line, "R: Rising edge".
        if (event->type() == QEvent::ToolTip) {
            const auto help = static_cast<QHelpEvent *>(event);
            const int i = hit(help->pos());
            const QString line = i >= 0 ? legend_line(codes().at(i)) : QString();
            if (line.isEmpty())
                QToolTip::hideText();
            else
                QToolTip::showText(help->globalPos(), line, this);
            return true;
        }
        return QWidget::event(event);
    }

private:
    static const int Gap = 2;
    static const int Margin = 3;
    // The channel header's 20px boxes at the default font size (12pt),
    // scaled with the Font size, not the line height (which some fonts
    // make far taller).
    int box() const { return std::max(16, qRound(20.0 * QFontInfo(font()).pointSizeF() / 12.0)); }
    QRectF box_rect(int i) const
    {
        const int b = box();
        return QRectF(Margin + i * (b + Gap) + 0.5, Margin + 0.5, b - 1, b - 1);
    }
    int hit(const QPoint &pos) const
    {
        for (int i = 0; i < 5; i++) {
            if (box_rect(i).adjusted(-1, -Margin, Gap, Margin).contains(pos))
                return i;
        }
        return -1;
    }
    QString legend_line(QChar code) const
    {
        const int line = QStringLiteral("X01RFC").indexOf(code);
        return line >= 0 && line < _legend.size() ? _legend.at(line) : QString();
    }
    void update_name()
    {
        QString letter, meaning;
        split_legend_line(legend_line(_code), letter, meaning);
        setAccessibleName(_column.isEmpty() ?
            bus_text("IDS_DLG_ACC_CELL1", "%1: %2").arg(_row, meaning) :
            bus_text("IDS_DLG_ACC_CELL", "%1, %2: %3").arg(_row, _column, meaning));
    }

    QChar _code = QLatin1Char('X');
    int _hover = -1;
    QString _row;
    QString _column;
    QStringList _legend;
};

// A channel's name that gives way to the conditions beside it, shortened
// with an ellipsis and complete in its tooltip.
// The stage list's rows. Painted without the hover state: the themes'
// hover border took 2px from a row's text, which rewrapped lines near the
// edge under the pointer, and in Light and Frappe a hovered selected row
// lost its selection colours and with them its text. The selection marks
// the stage being edited. The text stays clear of a strip at the right,
// where the row's + and x buttons sit; the row's background runs under it.
class StageRowDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    int reserve = 0;
    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QStyleOptionViewItem plain(option);
        plain.state &= ~QStyle::State_MouseOver;
        const QWidget *widget = option.widget;
        QStyle *style = widget ? widget->style() : QApplication::style();
        style->drawPrimitive(QStyle::PE_PanelItemViewItem, &plain, painter, widget);
        plain.rect.setRight(plain.rect.right() - reserve);
        QStyledItemDelegate::paint(painter, plain, index);
    }
};

// A stage row's + (add a stage after it) or x (remove it): a box like the
// channel grid's buttons, in the dock's colours (colors), filled so it reads
// on a selected row too.
class StageButton : public QAbstractButton
{
public:
    StageButton(bool add, QWidget *colors, QWidget *parent) :
        QAbstractButton(parent), _add(add), _colors(colors)
    {
        // The list keeps the focus; its Insert and Delete keys do the same.
        setFocusPolicy(Qt::NoFocus);
    }
    int box() const { return std::max(16, qRound(20.0 * QFontInfo(font()).pointSizeF() / 12.0)); }
    QSize sizeHint() const override { return QSize(box(), box()); }

protected:
    void enterEvent(QEnterEvent *event) override
    {
        update();
        QAbstractButton::enterEvent(event);
    }
    void leaveEvent(QEvent *event) override
    {
        update();
        QAbstractButton::leaveEvent(event);
    }
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QPalette pal = _colors->palette();
        const bool enabled = isEnabled();
        const bool down = enabled && isDown();
        const QColor text = pal.color(enabled ? QPalette::Active : QPalette::Disabled, QPalette::WindowText);
        const QColor accent = pal.color(QPalette::Active, QPalette::Highlight);
        QColor edge = text;
        edge.setAlphaF(0.35);
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        p.setPen(QPen(enabled && (underMouse() || down) ? accent : edge, 1));
        p.setBrush(down ? accent : pal.color(QPalette::Active, QPalette::Window));
        p.drawRoundedRect(r, 2, 2);
        p.setPen(QPen(down ? pal.color(QPalette::Active, QPalette::HighlightedText) : text,
                      std::max(1.5, 2 * box() / 20.0), Qt::SolidLine, Qt::RoundCap));
        const QPointF c = r.center();
        const double a = r.width() * (_add ? 0.26 : 0.19);
        if (_add) {
            p.drawLine(c - QPointF(a, 0), c + QPointF(a, 0));
            p.drawLine(c - QPointF(0, a), c + QPointF(0, a));
        } else {
            p.drawLine(c - QPointF(a, a), c + QPointF(a, a));
            p.drawLine(c + QPointF(-a, a), c + QPointF(a, -a));
        }
    }

private:
    bool _add;
    QWidget *_colors;
};

class ElidedLabel : public QLabel
{
public:
    explicit ElidedLabel(QWidget *parent) : QLabel(parent)
    {
    }
    QSize minimumSizeHint() const override
    {
        // About five characters of the name stay readable.
        return QSize(5 * fontMetrics().averageCharWidth() + fontMetrics().horizontalAdvance(QChar(0x2026)),
                     QLabel::minimumSizeHint().height());
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        const QRect r = contentsRect();
        const QString shown = fontMetrics().elidedText(text(), Qt::ElideRight, r.width());
        setToolTip(shown == text() ? QString() : text());
        style()->drawItemText(&p, r, Qt::AlignLeft | Qt::AlignVCenter, palette(), isEnabled(), shown, foregroundRole());
    }
};
}

// Conditions by channel: a row per channel, named as on the channel
// headers, and a CodeCell per pattern. Only one cell takes Tab, so the
// grid is one stop; the arrow keys move within it.
class ChannelGrid : public QWidget
{
public:
    explicit ChannelGrid(QWidget *parent) : QWidget(parent), _layout(new QGridLayout(this))
    {
        _layout->setContentsMargins(0, 0, 0, 0);
        _layout->setHorizontalSpacing(8);
        _layout->setVerticalSpacing(1);
    }

    std::function<void(int column, int channel, QChar code)> on_set;

    void set_titles(const QStringList &titles)
    {
        if (titles == _titles)
            return;
        const bool rebuild = titles.size() != _titles.size();
        _titles = titles;
        if (rebuild)
            build();
        else
            relabel();
    }
    void set_rows(const QVector<int> &channels, const QMap<int, QString> &names, const QStringList &legend)
    {
        _names = names;
        _legend = legend;
        if (channels != _channels) {
            _channels = channels;
            build();
        } else {
            relabel();
        }
    }
    // Missing channels are don't care.
    void set_codes(int column, const trigger::ChannelPattern &pattern)
    {
        for (int row = 0; row < _cells.size(); row++) {
            if (column < _cells.at(row).size())
                _cells.at(row).at(column)->set_code(pattern.value(_channels.at(row), QLatin1Char('X')));
        }
    }
    // Row by row, for the dock's Tab order.
    QList<QWidget *> cells() const
    {
        QList<QWidget *> list;
        for (const auto &row : _cells) {
            for (auto cell : row)
                list << cell;
        }
        return list;
    }
    bool isEmpty() const { return _channels.isEmpty(); }
    // What a column without a title edits, for the cells' spoken names
    // (the serial condition the switch shows).
    void set_column_name(const QString &name)
    {
        if (name == _column_name)
            return;
        _column_name = name;
        relabel();
    }

private:
    void build()
    {
        while (QLayoutItem *item = _layout->takeAt(0)) {
            if (QWidget *w = item->widget()) {
                w->hide();
                w->deleteLater();
            }
            delete item;
        }
        _headers.clear();
        _labels.clear();
        _cells.clear();
        const int first = _titles.isEmpty() ? 0 : 1;
        for (int column = 0; column < _titles.size(); column++) {
            auto header = new QLabel(this);
            header->setAlignment(Qt::AlignCenter);
            _layout->addWidget(header, 0, column + 1);
            _headers << header;
        }
        const int columns = std::max(1, (int)_titles.size());
        // The names take what they need (shortened when the dock is
        // narrow); spare room goes after the buttons, so a name stays near
        // its conditions.
        for (int column = 0; column <= 3; column++)
            _layout->setColumnStretch(column, column == columns + 1 ? 1 : 0);
        // An empty column takes no room; the spacer gives it some.
        _layout->addItem(new QSpacerItem(0, 0, QSizePolicy::Expanding, QSizePolicy::Minimum), 0, columns + 1);
        for (int row = 0; row < _channels.size(); row++) {
            auto label = new ElidedLabel(this);
            _layout->addWidget(label, row + first, 0);
            _labels << label;
            QVector<CodeCell *> cells;
            for (int column = 0; column < columns; column++) {
                auto cell = new CodeCell(this);
                const int channel = _channels.at(row);
                cell->on_set = [this, column, channel](QChar code) {
                    if (on_set)
                        on_set(column, channel, code);
                };
                cell->on_move = [this, row, column](int down, int right) { move_focus(row + down, column + right); };
                _layout->addWidget(cell, row + first, column + 1);
                cells << cell;
            }
            _cells << cells;
        }
        _current_row = _current_column = 0;
        move_focus(0, 0, false);
        relabel();
    }
    void relabel()
    {
        for (int column = 0; column < _headers.size() && column < _titles.size(); column++)
            _headers.at(column)->setText(_titles.at(column));
        for (int row = 0; row < _labels.size(); row++) {
            const QString name = _names.value(_channels.at(row), QString::number(_channels.at(row)));
            _labels.at(row)->setText(name);
            for (int column = 0; column < _cells.at(row).size(); column++)
                _cells.at(row).at(column)->set_names(name, column < _titles.size() ? _titles.at(column) : _column_name, _legend);
        }
    }
    void move_focus(int row, int column, bool focus = true)
    {
        if (_cells.isEmpty())
            return;
        row = std::max(0, std::min(row, (int)_cells.size() - 1));
        column = std::max(0, std::min(column, (int)_cells.at(row).size() - 1));
        if (_current_row < _cells.size() && _current_column < _cells.at(_current_row).size())
            _cells.at(_current_row).at(_current_column)->setFocusPolicy(Qt::ClickFocus);
        _current_row = row;
        _current_column = column;
        CodeCell *cell = _cells.at(row).at(column);
        cell->setFocusPolicy(Qt::StrongFocus);
        if (focus)
            cell->setFocus(Qt::OtherFocusReason);
    }

    QGridLayout *_layout;
    QStringList _titles;
    QVector<int> _channels;
    QMap<int, QString> _names;
    QStringList _legend;
    QString _column_name;
    QVector<QLabel *> _headers;
    QVector<QLabel *> _labels;
    QVector<QVector<CodeCell *>> _cells;
    int _current_row = 0;
    int _current_column = 0;
};

class PageStack : public QWidget
{
public:
    explicit PageStack(QWidget *parent) : QWidget(parent), _layout(new PageLayout())
    {
        _layout->setContentsMargins(0, 0, 0, 0);
        setLayout(_layout);
    }
    QStackedLayout *stack() const { return _layout; }
    void addWidget(QWidget *page) { _layout->addWidget(page); }
    void removeWidget(QWidget *page) { _layout->removeWidget(page); }
    QWidget *widget(int index) const { return _layout->widget(index); }
    int count() const { return _layout->count(); }
    int currentIndex() const { return _layout->currentIndex(); }
    QWidget *currentWidget() const { return _layout->currentWidget(); }
    void setCurrentIndex(int index)
    {
        // The height follows the page.
        _layout->setCurrentIndex(index);
        _layout->invalidate();
        updateGeometry();
    }

private:
    PageLayout *_layout;
};

const int TriggerDock::MinTrigPosition = 1;

namespace {
    // Field Error red, as in the search dialog.
    const char *const ErrorFieldStyle = "QLineEdit { color: #e04848; }";
    const char *const ErrorLabelStyle = "QLabel { color: #e04848; }";
    // Marks the fields, boxes and sliders whose wheel scrolls the dock until
    // they have the focus (guard_wheel()).
    const char *const WheelGuardProperty = "dsvWheelGuard";
}

namespace {
    // A label as part of a spoken name: "Start Flag: " -> "Start Flag"
    // (Chinese labels end in a full-width colon).
    QString spoken(const QString &label)
    {
        QString text = label.trimmed();
        if (text.endsWith(QLatin1Char(':')) || text.endsWith(QChar(0xFF1A)))
            text.chop(1);
        return text.trimmed();
    }
}

namespace {
    // The themes leave no gap between a check box and its text (radio
    // buttons get 5px); these two carry their own text.
    const QString CheckBoxGap = QStringLiteral("QCheckBox { spacing: 5px; }");
}

TriggerDock::TriggerDock(QWidget *parent, SigSession *session) :
    QScrollArea(parent),
    _session(session)
{
    // The scroll range changes once the layouts have settled after a
    // readback changed height; that is when the anchor can be put back.
    connect(verticalScrollBar(), &QScrollBar::rangeChanged, this, [this] {
        QTimer::singleShot(0, this, &TriggerDock::restore_scroll_anchor);
    });
    _bus_group = nullptr;
    _bus_hint = nullptr;
    _bus_add = nullptr;
    _summary_row = nullptr;
    _measure_label = nullptr;
    _applying_bus = false;
    _preferred_width = 0;
    this->setWidgetResizable(true);
    // update_min_width() keeps the dock wide enough instead.
    this->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    _cur_ch_num = 16;
    if (_session->get_device()->have_instance()) {
        _session->get_device()->get_config_int16(SR_CONF_TOTAL_CH_NUM, _cur_ch_num);
    }

    _serial_hex_label = NULL;
    _serial_hex_lineEdit = NULL;
    _stage_pages = nullptr;
    _stage_box = nullptr;
    _stage_grid = nullptr;
    _serial_grid = nullptr;
    _serial_flag_tabs = nullptr;
    _is_serial_val_setting = false;

    _widget = new QWidget(this);
    _measure_label = new QLabel(_widget);
    _measure_label->setWordWrap(true);
    _measure_label->setTextFormat(Qt::PlainText);
    _measure_label->hide();
    _simple_radioButton = new QRadioButton(_widget);
    _simple_radioButton->setChecked(true);
    _adv_radioButton = new QRadioButton(_widget);
    _serial_radioButton = new QRadioButton(_widget);
    _mode_note = new QLabel(_widget);
    _mode_note->setWordWrap(true);
    _mode_note->hide();
    _lock_note = new QLabel(_widget);
    _lock_note->setWordWrap(true);
    _lock_note->hide();
    // The channel headers' conditions are the simple trigger's (the headers
    // grey them out for the other types); Advanced offers to take them over.
    _copy_simple = new QPushButton(_widget);
    _copy_simple->hide();
    connect(_copy_simple, &QPushButton::clicked, this, [this] {
        if (_value0_lineEdit_list.isEmpty() || _session->is_working())
            return;
        write_pattern(_value0_lineEdit_list.at(0), ext32_field(_value0_ext32_lineEdit_list, 0),
                      conditions_only(simple_pattern()));
        select_stage(0);
        update_summary();
        emit trigger_changed();
    });
    // The stage list: each active stage in words; picking one edits it.
    _stage_list = new QListWidget(_widget);
    _stage_list->setWordWrap(true);
    _stage_list->setResizeMode(QListView::Adjust);
    _stage_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    _stage_list->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    _stage_list->setSelectionMode(QAbstractItemView::SingleSelection);
    // Its keys (Insert, Delete), and its viewport's size: the list's own
    // Resize comes before it resizes the viewport the rows are measured in.
    _stage_list->installEventFilter(this);
    _stage_list->viewport()->installEventFilter(this);
    _stage_delegate = new StageRowDelegate(_stage_list);
    _stage_list->setItemDelegate(_stage_delegate);
    // Each row's + and x, laid over its right end (fit_stage_list()).
    for (int i = 0; i < TriggerStages; i++) {
        auto add = new StageButton(true, _widget, _stage_list->viewport());
        auto remove = new StageButton(false, _widget, _stage_list->viewport());
        add->hide();
        remove->hide();
        connect(add, &QAbstractButton::clicked, this, [this, i] { insert_stage(i); });
        connect(remove, &QAbstractButton::clicked, this, [this, i] { remove_stage(i); });
        _stage_add_buttons.push_back(add);
        _stage_remove_buttons.push_back(remove);
    }
    _stage_then = new QLabel(_widget);
    _stage_then->setWordWrap(true);
    connect(_stage_list, &QListWidget::currentRowChanged, this, [this](int row) {
        if (row >= 0)
            select_stage(row);
    });

    // What the simple trigger fires on: its conditions live on the channel
    // headers, which may be scrolled out of view.
    _summary_row = new QWidget(_widget);
    _summary_label = new QLabel(_summary_row);
    _summary_label->setWordWrap(true);
    _summary_label->setTextFormat(Qt::PlainText);
    _clear_all_button = new QPushButton(_summary_row);
    auto summary_layout = new QHBoxLayout(_summary_row);
    summary_layout->setContentsMargins(0, 0, 0, 0);
    // At the top of the lines kept for it (update_text_reserves()). Placed
    // there rather than aligned there: Qt pads top-aligned text, which a
    // reserve in whole lines would have to guess.
    summary_layout->addWidget(_summary_label, 1, Qt::AlignTop);
    _summary_label->installEventFilter(this);
    summary_layout->addWidget(_clear_all_button, 0, Qt::AlignTop);
    connect(_clear_all_button, SIGNAL(clicked()), this, SLOT(clear_all_triggers()));

    _position_label = new QLabel(_widget);
    _position_spinBox = new PopupLineEdit(_widget);
    _position_spinBox->setRange(MinTrigPosition, DS_MAX_TRIG_PERCENT);
    _position_spinBox->setValue(1);
   // _position_spinBox->setButtonSymbols(QAbstractSpinBox::NoButtons);
    _position_slider = new QSlider(Qt::Horizontal, _widget);
    _position_slider->setRange(MinTrigPosition, DS_MAX_TRIG_PERCENT);
    connect(_position_slider, SIGNAL(valueChanged(int)), _position_spinBox, SLOT(setValue(int)));
    connect(_position_spinBox, SIGNAL(valueChanged(int)), _position_slider, SLOT(setValue(int)));
    connect(_position_slider, &QSlider::valueChanged, this, [this] { update_position_help(); });
    _position_label->setBuddy(_position_spinBox);

    // The stage list's heading. The stage count box is never shown: the
    // rows' + and x set the count, and the box keeps it, as the session
    // file and the control interface read it.
    _stages_label = new QLabel(_widget);
    _stages_label->setDisabled(true);
    stages_comboBox = new DsComboBox(_widget);

    for (int i = 1; i <= TriggerStages; i++){
        stages_comboBox->addItem(QString::number(i));
    }

    stages_comboBox->setDisabled(true);
    stages_comboBox->hide();
    _stages_label->setBuddy(_stage_list);

    // No tabs: the radio buttons choose the page, and tabs would let viewing
    // a page change the trigger type.
    _adv_pages = new PageStack(_widget);
    // Room between the bus group's frame and the stage editor's, which used
    // to have the stage tab between them.
    _adv_pages->setContentsMargins(0, 4, 0, 0);
    _adv_pages->setDisabled(true);
    setup_adv_tab();
    setup_bus_editor();
    update_tab_order();

    connect(_adv_pages->stack(), SIGNAL(currentChanged(int)), this, SLOT(update_bus_editor()));

    connect(_simple_radioButton, SIGNAL(clicked()), this, SLOT(simple_trigger()));
    connect(_adv_radioButton, SIGNAL(clicked()), this, SLOT(adv_trigger()));
    connect(_serial_radioButton, SIGNAL(clicked()), this, SLOT(serial_trigger()));
    connect(stages_comboBox, SIGNAL(currentIndexChanged(int)), this, SLOT(widget_enable(int)));


    QVBoxLayout *layout = new QVBoxLayout(_widget);
    // The trigger type, then what it fires on and where: more room between
    // the two than within either, so the summary doesn't read as a fourth
    // choice.
    QVBoxLayout *modes_layout = new QVBoxLayout();
    modes_layout->setSpacing(5);
    modes_layout->addWidget(_simple_radioButton);
    modes_layout->addWidget(_adv_radioButton);
    modes_layout->addWidget(_serial_radioButton);
    modes_layout->addWidget(_mode_note);
    modes_layout->addWidget(_lock_note);
    modes_layout->addWidget(_copy_simple, 0, Qt::AlignLeft);
    QGridLayout *gLayout = new QGridLayout();
    gLayout->setVerticalSpacing(5);
    gLayout->addWidget(_summary_row, 0, 0, 1, 3);
    gLayout->addWidget(_position_label, 1, 0);
    gLayout->addWidget(_position_spinBox, 1, 1);
    //tr
    gLayout->addWidget(new QLabel("%", _widget), 1, 2);
    gLayout->addWidget(_position_slider, 2, 0, 1, 3);
    gLayout->setColumnStretch(2, 1);

    layout->addLayout(modes_layout);
    layout->addSpacing(8);
    layout->addLayout(gLayout);
    layout->addWidget(_stages_label);
    layout->addWidget(_stage_list);
    layout->addWidget(_stage_then);
    layout->addWidget(_bus_group);
    layout->addWidget(_bus_hint);
    layout->addWidget(_bus_add, 0, Qt::AlignLeft);
    layout->addWidget(_adv_pages);
    layout->addStretch(1);
    _widget->setLayout(layout);

    this->setWidget(_widget);
    _widget->setObjectName("triggerWidget");

    guard_wheel();
    ADD_UI(this);
    update_mode_availability();
    update_mode_sections();
    update_view();
}

TriggerDock::~TriggerDock()
{
    REMOVE_UI(this);
    // Qt deletes the children after this destructor, when the members are
    // gone, and some signal on the way (destroyed, a stack losing its page):
    // none of that may reach the dock's slots and lambdas.
    for (QObject *child : findChildren<QObject *>())
        disconnect(child, nullptr, this, nullptr);
}

void TriggerDock::retranslateUi()
{
    if (_bus_group) {
        _bus_group->setTitle(bus_text("IDS_DLG_BUS_TITLE", "Parallel bus"));
        _bus_apply->setText(bus_text("IDS_DLG_BUS_APPLY", "Apply"));
        // Names the state it sets, as the value field then shows it.
        _bus_clear->setText(bus_text("IDS_DLG_BUS_CLEAR", "Don't care"));
        _bus_clear->setToolTip(bus_text("IDS_DLG_BUS_CLEAR_HELP", "Set this bus's data channels to don't care in the selected trigger pattern."));
        _bus_value->setToolTip(bus_text("IDS_DLG_BUS_VALUE_HELP", "Hex value (optional 0x prefix). Applying replaces data-channel triggers only."));
        _bus_value->setAccessibleName(bus_text("IDS_DLG_BUS_VALUE", "Bus hex value"));
        _bus_pattern_combo->setItemText(0, bus_text("IDS_DLG_BUS_PATTERN0", "Pattern 1"));
        _bus_pattern_combo->setItemText(1, bus_text("IDS_DLG_BUS_PATTERN1", "Pattern 2"));
        _bus_hint->setText(bus_text("IDS_DLG_BUS_CONFIGURE", "Configure a Parallel decoder to enter a bus trigger value."));
        _bus_add->setText(bus_text("IDS_DLG_BUS_ADD_DECODER", "Add a Parallel decoder..."));
        update_view();
    }
    _simple_radioButton->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SIMPLE_TRIGGER), "Simple trigger"));
    _adv_radioButton->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ADVANCED_TRIGGER), "Advanced trigger"));
    _serial_radioButton->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SERIAL_TRIGGER), "Serial trigger"));
    // Not IDS_DLG_TRIGGER_POSITION: the oscilloscope trigger dock keeps that one.
    _position_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_POSITION_LABEL), "Trigger position:"));
    _stages_label->setText(bus_text("IDS_DLG_TRIG_STAGES_LIST", "Stages:"));
    _serial_start_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_START_FLAG), "Start condition:"));
    _serial_stop_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_STOP_FLAG), "Stop condition:"));
    _serial_edge_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_CLOCK_FLAG), "Clock edge:"));
    _serial_data_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_DATA_CHANNEL), "Data channel:"));
    _serial_value_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_DATA_VALUE), "Data value:"));
    _serial_hex_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SERIAL_HEX), "Hex:"));
    _serial_hex_lineEdit->setPlaceholderText(bus_text("IDS_DLG_BUS_CUSTOM", "Mixed"));
    // The serial conditions' switch above their grid.
    _serial_flag_tabs->setTabText(0, bus_text("IDS_DLG_SER_TAB_START", "Start"));
    _serial_flag_tabs->setTabText(1, bus_text("IDS_DLG_SER_TAB_STOP", "Stop"));
    _serial_flag_tabs->setTabText(2, bus_text("IDS_DLG_SER_TAB_CLOCK", "Clock"));
    const QString matches = bus_text("IDS_DLG_TRIG_MATCHES", "matches");
    const QString differs = bus_text("IDS_DLG_TRIG_DIFFERS", "doesn't match");
    for (auto list : {&_inv0_comboBox_list, &_inv1_comboBox_list}) {
        for (auto combo : *list) {
            combo->setItemText(0, matches);
            combo->setItemText(1, differs);
        }
    }
    _stage_then->setText(bus_text("IDS_DLG_TRIG_THEN", "Then the trigger fires."));
    _copy_simple->setText(bus_text("IDS_DLG_TRIG_COPY_SIMPLE", "Copy simple trigger to stage 1"));
    _copy_simple->setToolTip(bus_text("IDS_DLG_TRIG_COPY_SIMPLE_HELP",
        "Replaces stage 1's pattern 1 with the simple trigger's conditions, set beside the channel names."));
    _stage_list->setAccessibleName(spoken(_stages_label->text()));
    _stage_list->setAccessibleDescription(bus_text("IDS_DLG_TRIG_STAGE_KEYS",
        "Insert adds a stage after the selected one, Delete removes it."));
    for (int i = 0; i < _stage_add_buttons.size(); i++) {
        const QString add = bus_text("IDS_DLG_TRIG_ADD_STAGE", "Add a stage after stage %1").arg(i + 1);
        const QString remove = bus_text("IDS_DLG_TRIG_REMOVE_STAGE", "Remove stage %1").arg(i + 1);
        _stage_add_buttons.at(i)->setToolTip(add);
        _stage_add_buttons.at(i)->setAccessibleName(add);
        _stage_remove_buttons.at(i)->setToolTip(remove);
        _stage_remove_buttons.at(i)->setAccessibleName(remove);
    }

    const QString legend = legend_lines().join(QLatin1Char('\n'));
    update_legends();
    for (auto field : {_serial_start_lineEdit, _serial_stop_lineEdit, _serial_edge_lineEdit, _serial_value_lineEdit})
        field->setToolTip(legend);
    if (_cur_ch_num == 32) {
        for (auto field : {_serial_start_ext32_lineEdit, _serial_stop_ext32_lineEdit, _serial_edge_ext32_lineEdit})
            field->setToolTip(legend);
    }
    _data_bits_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_DATA_BITS), "Data bits:"));

    const QString match_help = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MATCH_HELP),
        "Matches: the pattern matches when the channels show it. Doesn't match: when they don't.");
    const QString logic_help = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_LOGIC_HELP),
        "How the two patterns combine: both must match (And) or either one (Or).");
    for (auto combo : _inv0_comboBox_list)
        combo->setToolTip(match_help);
    for (auto combo : _inv1_comboBox_list)
        combo->setToolTip(match_help);
    for (auto combo : _logic_comboBox_list)
        combo->setToolTip(logic_help);
    for (auto list : {&_value0_lineEdit_list, &_value1_lineEdit_list,
                      &_value0_ext32_lineEdit_list, &_value1_ext32_lineEdit_list}) {
        for (auto field : *list)
            field->setToolTip(legend);
    }
    for (auto field : _count_spinBox_list)
        field->setToolTip(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_COUNTER_HELP),
            "How many matches the stage needs before the next stage, or the trigger, follows."));
    for (auto box : _contiguous_checkbox_list)
        box->setToolTip(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_CONTIGUOUS_HELP),
            "The matches must be on consecutive samples, for example a level that lasts that many samples."));

    for (auto label : _count_exp_label_list)
        label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_COUNTER_LABEL), "Counter:"));
    for (auto label : _duration_label_list)
        label->setText(bus_text("IDS_DLG_TRIG_DURATION_LABEL", "Duration:"));
    const QString duration_help = bus_text("IDS_DLG_TRIG_DURATION_HELP",
        "How long the matches in a row last at the sample rate of the next capture "
        "(with an external clock, the rate set in Options). Type a time such as 2.5 \u00B5s or 2.5u "
        "to set the counter; it rounds up to whole samples, and a number without a unit keeps the unit shown. "
        "Another sample rate keeps the counter, so the duration changes with it.");
    for (auto field : _duration_lineEdit_list)
        field->setToolTip(duration_help);

    for (auto box : _contiguous_checkbox_list)
        box->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_CONTIGUOUS), "in a row"));

    _clear_all_button->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_CLEAR_ALL), "Clear all"));
    _clear_all_button->setToolTip(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_CLEAR_ALL_HELP),
        "Remove every channel's trigger condition."));
    update_summary();
    for (auto label : _pattern0_label_list)
        label->setText(bus_text("IDS_DLG_BUS_PATTERN0", "Pattern 1"));
    for (auto label : _pattern1_label_list)
        label->setText(bus_text("IDS_DLG_BUS_PATTERN1", "Pattern 2"));
    update_accessible_names();
    update_mode_availability();
    // The grids' column titles and the stage box's title.
    update_grid_rows();
    if (_stage_pages)
        _stage_box->setTitle(QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ACC_STAGE_TAB), "Stage %1")).arg(_stage_pages->currentIndex() + 1));
    update_min_width();
}


void TriggerDock::update_accessible_names()
{
    const QString in_stage = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ACC_STAGE), "Stage %1: %2");
    const QString channels = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ACC_CHANNELS), "%1, channels %2 to %3");
    const QString match = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ACC_MATCH), "%1, comparison");
    const QString logic = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ACC_LOGIC), "How the patterns combine");
    const QString counter = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_COUNTER), "Counter");
    const QString contiguous = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ACC_CONTIGUOUS), "matches in a row");
    const QString pattern[2] = {bus_text("IDS_DLG_BUS_PATTERN0", "Pattern 1"),
                                bus_text("IDS_DLG_BUS_PATTERN1", "Pattern 2")};
    const QString low_bits[2] = {QStringLiteral("15"), QStringLiteral("0")};
    const QString high_bits[2] = {QStringLiteral("31"), QStringLiteral("16")};

    // The stage fields share their visible labels ("Pattern 0", the bit
    // rulers) and differ only by tab, so each name says all of it.
    for (int i = 0; i < _value0_lineEdit_list.size(); i++) {
        const QString stage = QString::number(i + 1);
        const auto name = [&](const auto &list, const QString &what) {
            if (i < list.size())
                list.at(i)->setAccessibleName(in_stage.arg(stage, what));
        };
        // On Linux and macOS a combo box's name is its value ("==", "And"),
        // and these have no label beside them: the description says it.
        // Windows reads the name (and the tooltip as description).
        const auto name_combo = [&](const auto &list, const QString &what) {
            if (i >= list.size())
                return;
            const QString text = in_stage.arg(stage, what);
            list.at(i)->setAccessibleName(text);
#ifdef Q_OS_UNIX
            list.at(i)->setAccessibleDescription(QStringLiteral("%1. %2").arg(text, list.at(i)->toolTip()));
#endif
        };
        name(_value0_ext32_lineEdit_list, channels.arg(pattern[0], high_bits[0], high_bits[1]));
        name(_value0_lineEdit_list, channels.arg(pattern[0], low_bits[0], low_bits[1]));
        name_combo(_inv0_comboBox_list, match.arg(pattern[0]));
        name_combo(_logic_comboBox_list, logic);
        name(_value1_ext32_lineEdit_list, channels.arg(pattern[1], high_bits[0], high_bits[1]));
        name(_value1_lineEdit_list, channels.arg(pattern[1], low_bits[0], low_bits[1]));
        name_combo(_inv1_comboBox_list, match.arg(pattern[1]));
        name(_contiguous_checkbox_list, contiguous);
        name(_count_spinBox_list, counter);
        name(_duration_lineEdit_list, bus_text("IDS_DLG_TRIG_DURATION", "Duration"));
    }

    // Serial flags: one label over one or (32 channels) two fields.
    const bool ext32 = _cur_ch_num == 32;
    const struct { QLabel *label; PopupLineEdit *low, *high; } flags[] = {
        {_serial_start_label, _serial_start_lineEdit, ext32 ? _serial_start_ext32_lineEdit : nullptr},
        {_serial_stop_label, _serial_stop_lineEdit, ext32 ? _serial_stop_ext32_lineEdit : nullptr},
        {_serial_edge_label, _serial_edge_lineEdit, ext32 ? _serial_edge_ext32_lineEdit : nullptr},
    };
    for (const auto &flag : flags) {
        const QString what = spoken(flag.label->text());
        flag.low->setAccessibleName(channels.arg(what, low_bits[0], low_bits[1]));
        if (flag.high)
            flag.high->setAccessibleName(channels.arg(what, high_bits[0], high_bits[1]));
    }
    // It sits in a row of its own, apart from its label.
    _serial_hex_lineEdit->setAccessibleName(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ACC_SERIAL_HEX), "Data value in hex"));

    _position_slider->setAccessibleName(spoken(_position_label->text()));
    if (_bus_group) {
        _bus_combo->setAccessibleName(bus_text("IDS_DLG_BUS_TITLE", "Parallel bus"));
        const QString target = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ACC_BUS_PATTERN), "Pattern the bus value sets");
        _bus_pattern_combo->setAccessibleName(target);
#ifdef Q_OS_UNIX
        _bus_pattern_combo->setAccessibleDescription(target);
#endif
    }
}

void TriggerDock::reStyle()
{
    highlight_fields();
    update_min_width();
}

void TriggerDock::simple_trigger()
{
    _stages_label->setDisabled(true);
    stages_comboBox->setDisabled(true);
    _adv_pages->setDisabled(true);
    update_mode_sections();
    update_bus_editor();
    update_trigger_mode();
}

void TriggerDock::update_mode_sections()
{
    // The simple trigger uses the position and the bus editor; the advanced
    // trigger adds the stage count and the stage editor (the bus editor
    // fills a stage's pattern); the serial trigger has its own editor and no
    // use for the bus editor.
    const bool simple = _simple_radioButton->isChecked();
    const bool stages = _adv_radioButton->isChecked();
    _stages_label->setVisible(stages);
    _stage_list->setVisible(stages);
    _stage_then->setVisible(stages);
    update_bus_visibility();
    _adv_pages->setVisible(!simple);
    update_summary();
    update_min_width();
}

void TriggerDock::update_min_width()
{
    // UpdateFont() also runs while the dock is still being built.
    if (!_widget->layout())
        return;
    _widget->layout()->activate();
    const int scrollbar = verticalScrollBar()->sizeHint().width();
    const int chrome = scrollbar + 2 * frameWidth();
    setMinimumWidth(_widget->minimumSizeHint().width() + chrome);

    // It asks for the width of its widest parts, the stage editor and the
    // bus editor, shown or not, so switching the trigger type doesn't resize
    // it, in any language. Wrapped text (the summary, the hints) wraps to
    // that; left to QScrollArea, the dock asked for whatever width its text
    // wanted before it was first shown, and kept it.
    const QMargins margins = _widget->layout()->contentsMargins();
    // Pages not shown yet keep the sizes their inner layouts cached before
    // UpdateFont() set the pattern fields' widths (Qt revalidates nested
    // layouts when a widget is shown), and would measure narrower than they
    // show.
    for (QWidget *page : {_stage_pages->currentWidget(), static_cast<QWidget *>(_stage_grid),
                          static_cast<QWidget *>(_stage_box), static_cast<QWidget *>(_serial_grid),
                          static_cast<QWidget *>(_serial_groupBox)}) {
        if (page && page->layout())
            page->layout()->activate();
    }
    const int widest = std::max(_adv_pages->minimumSizeHint().width(), _bus_group->minimumSizeHint().width());
    const int preferred = std::max(minimumWidth(), widest + margins.left() + margins.right() + chrome);
    if (preferred != _preferred_width) {
        _preferred_width = preferred;
        updateGeometry();
    }
    update_text_reserves();
}

QSize TriggerDock::sizeHint() const
{
    QSize size = QScrollArea::sizeHint();
    if (_preferred_width > 0)
        size.setWidth(_preferred_width);
    return size;
}

void TriggerDock::update_bus_visibility()
{
    // Without a Parallel decoder the editor has nothing to work on, and its
    // disabled controls took a stage editor's worth of room: one line saying
    // what it needs stands in for it, readable rather than greyed out.
    const bool used = _simple_radioButton->isChecked() || _adv_radioButton->isChecked();
    const bool configured = !_buses.isEmpty();
    _bus_group->setVisible(used && configured);
    _bus_hint->setVisible(used && !configured);
    _bus_add->setVisible(used && !configured);
}

void TriggerDock::update_bus_metrics()
{
    if (!_bus_group)
        return;
    const QFontMetrics fm(_bus_group->font());
    // The title sits on the frame; keep the first row clear of it (the
    // stage box's "Stage n" too).
    _bus_group->layout()->setContentsMargins(9, fm.height() + 4, 9, 9);
    if (_stage_box)
        _stage_box->layout()->setContentsMargins(9, fm.height() + 4, 9, 9);
    // Qt's own minimum for the value field is the font's widest glyph, over
    // 150px in some UI fonts, and beside German's longer button labels it
    // set the dock's width. No more than a 32-bit value needs.
    const QFontMetrics value_fm(_bus_value->font());
    const int value_min = _bus_value->minimumSizeHint().width();
    const int value_frame = value_min - value_fm.maxWidth();
    _bus_value->setMinimumWidth(std::min(value_min,
        value_frame + value_fm.horizontalAdvance(QStringLiteral("0xFFFFFFFF")) + 4));
    // The lines kept for the status and the summary depend on the font too.
    update_text_reserves();
}

QString TriggerDock::summary_sample() const
{
    // The usual long one: an edge, a bus value, a level, and how many more.
    const QStringList lines = legend_lines();
    auto longest = [&](std::initializer_list<int> which) {
        QString longest_meaning;
        for (int line : which) {
            QString code, meaning;
            if (line < lines.size())
                split_legend_line(lines.at(line), code, meaning);
            if (meaning.size() > longest_meaning.size())
                longest_meaning = meaning;
        }
        return longest_meaning;
    };
    QVector<view::LogicSignal *> logic;
    for (auto signal : _session->get_signals()) {
        if (auto l = qobject_cast<view::LogicSignal *>(signal))
            logic.push_back(l);
    }
    std::sort(logic.begin(), logic.end(), [](view::LogicSignal *a, view::LogicSignal *b) {
        return a->get_index() < b->get_index();
    });
    auto name = [&](int i) { return i < logic.size() ? logic.at(i)->get_name() : QString::number(i); };
    const QString item = bus_text("IDS_DLG_TRIG_ITEM", "%1: %2");
    ConditionItems items;
    items.edges.push_back(QString(item).arg(name(0), longest({3, 4, 5})));
    items.levels.push_back(unbroken(bus_text("IDS_DLG_TRIG_BUS", "%1 = %2"))
        .arg(_buses.isEmpty() ? QStringLiteral("A") : _buses.first().name, bus_hex(0xFFFFFFFF, 32)));
    for (int i = 1; i < 16; i++)
        items.levels.push_back(QString(item).arg(name(i), longest({1, 2})));
    return bus_text("IDS_DLG_TRIG_SUMMARY", "Triggers on %1.").arg(conditions_phrase(items, false));
}

void TriggerDock::update_text_reserves()
{
    // The trigger summary keeps the lines its longer texts take at the
    // dock's width, so conditions being added don't push the editors below
    // down; the bus status keeps one line.
    if (!_bus_group || !_summary_row || !_measure_label || !_widget->layout())
        return;
    // The labels' own widths once they are laid out (they follow the dock's
    // width and its scroll bar coming and going); before, what they get at
    // the width the dock asks for, with the scroll bar.
    const QMargins margins = _widget->layout()->contentsMargins();
    const int content = std::max(width(), _preferred_width) - verticalScrollBar()->sizeHint().width()
        - 2 * frameWidth() - margins.left() - margins.right();
    auto width_of = [](const QWidget *label, int estimate) {
        return label->isVisible() && label->width() > 1 ? label->width() : estimate;
    };
    // At least two lines, or what the longest text takes, measured on a
    // hidden label set up like the real ones.
    auto reserve_for = [this](const QLabel *label, int width, const QStringList &texts) {
        _measure_label->setFont(label->font());
        _measure_label->ensurePolished();
        int height = 2 * QFontMetrics(label->font()).lineSpacing();
        for (const QString &text : texts) {
            _measure_label->setText(text);
            height = std::max(height, _measure_label->heightForWidth(std::max(width, 1)));
        }
        return height;
    };

    // Two lines: typing a value passes through short errors ("0x" isn't a
    // value yet), which shouldn't move the rows below at every key. A
    // longer message makes the row taller.
    auto bus_layout = qobject_cast<QGridLayout *>(_bus_group->layout());
    bus_layout->setRowMinimumHeight(BusStatusRow, 2 * QFontMetrics(_bus_status->font()).lineSpacing());

    const int summary_width = width_of(_summary_label,
        content - _clear_all_button->sizeHint().width() - _summary_row->layout()->spacing());
    if (_simple_radioButton->isChecked()) {
        // The long summary, or the empty state with its hint.
        const QString empty = QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_NONE), "No trigger: the capture starts at once."))
            + QLatin1Char(' ') + bus_text("IDS_DLG_TRIG_NONE_HINT", "Set conditions with the buttons beside each channel name.");
        _summary_row->setMinimumHeight(reserve_for(_summary_label, summary_width, {summary_sample(), empty}));
    } else {
        // The readback's lines, kept while typing so the editors below don't
        // move back and forth; a new type, stage count or width starts over.
        const QString key = QStringLiteral("%1|%2|%3").arg(_serial_radioButton->isChecked())
            .arg(stages_comboBox->currentIndex()).arg(summary_width);
        int height = reserve_for(_summary_label, summary_width, {_summary_label->text()});
        if (key == _readback_key)
            height = std::max(height, _readback_height);
        _readback_key = key;
        _readback_height = height;
        _summary_row->setMinimumHeight(height);
    }
}

bool TriggerDock::eventFilter(QObject *watched, QEvent *event)
{
    // Scrolling the dock over a field, box or slider scrolls the dock; the
    // wheel changes the value only once it has the focus.
    if (event->type() == QEvent::Wheel && watched->isWidgetType() &&
        watched->property(WheelGuardProperty).toBool() &&
        !static_cast<QWidget *>(watched)->hasFocus()) {
        QCoreApplication::sendEvent(viewport(), event);
        return true;
    }
    // A new width for the summary or the status may change their lines. On
    // the first show their resize comes before they count as visible.
    if ((event->type() == QEvent::Resize || event->type() == QEvent::Show) &&
        (watched == _summary_label || watched == _bus_status))
        update_text_reserves();
    if (event->type() == QEvent::Resize && _stage_list && watched == _stage_list->viewport())
        fit_stage_list();
    if (event->type() == QEvent::KeyPress && watched == _stage_list) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        if (key == Qt::Key_Insert || key == Qt::Key_Delete) {
            const int row = _stage_list->currentRow();
            if (key == Qt::Key_Insert)
                insert_stage(row);
            else
                remove_stage(row);
            return true;
        }
    }
    return QScrollArea::eventFilter(watched, event);
}

void TriggerDock::adv_trigger()
{
    enter_adv_mode(StagePage);
}

void TriggerDock::serial_trigger()
{
    enter_adv_mode(SerialPage);
}

void TriggerDock::enter_adv_mode(int page)
{
    QString reason;
    if (!trigger_modes_available(reason)) {
        // The buttons are disabled then; this only catches a stale state.
        _simple_radioButton->setChecked(true);
        simple_trigger();
        return;
    }
    _adv_pages->setCurrentIndex(page);
    widget_enable(0);
    update_trigger_mode();
}

bool TriggerDock::trigger_modes_available(QString &reason) const
{
    const auto device = _session->get_device();
    // A data file keeps the trigger it was saved with, to look at.
    if (device->is_file())
        return true;
    if (!device->is_hardware_logic()) {
        reason = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIGGER_MODES_NEED_DSLOGIC),
                     "The advanced and serial triggers need a DSLogic.");
        return false;
    }
    bool stream = false;
    device->get_config_bool(SR_CONF_STREAM, stream);
    if (stream) {
        reason = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIGGER_MODES_NO_STREAM),
                     "Stream mode has only the simple trigger.");
        return false;
    }
    return true;
}

void TriggerDock::update_mode_availability()
{
    if (!_session->get_device()->have_instance())
        return;
    QString reason;
    const bool available = trigger_modes_available(reason);
    for (auto radio : {_adv_radioButton, _serial_radioButton}) {
        radio->setEnabled(available);
        radio->setToolTip(available ? QString() : reason);
    }
    _mode_note->setText(reason);
    _mode_note->setVisible(!available);
    if (!available && !_simple_radioButton->isChecked()) {
        _simple_radioButton->setChecked(true);
        simple_trigger();
    }
}

void TriggerDock::update_trigger_mode()
{
    // Taken from the radio state, as enter_adv_mode() may fall back to the simple trigger.
    const bool adv = !_simple_radioButton->isChecked();
    if (adv == _session->is_adv_trigger())
        return;
    _session->set_adv_trigger(adv);
    emit trigger_changed();
}

void TriggerDock::widget_enable(int index)
{
    (void) index;

    // The stage count applies to the advanced trigger only.
    const bool stages = _adv_radioButton->isChecked();
    _stages_label->setDisabled(!stages);
    stages_comboBox->setDisabled(!stages);
    _adv_pages->setDisabled(_simple_radioButton->isChecked());
    update_stage_tabs();
    update_mode_sections();
    update_bus_editor();
}

void TriggerDock::update_stage_tabs()
{
    // The stage being edited stays within the active stages; the list shows
    // them (update_summary()).
    const int stages = std::max(1, std::min(stages_comboBox->currentText().toInt(),
                                            (int)_stage_page_list.size()));
    if (_stage_pages->currentIndex() >= stages)
        select_stage(stages - 1);
    update_summary();
}

void TriggerDock::insert_stage(int after)
{
    commit_typed_durations();
    auto stages = control_trigger().stages;
    if (stages.size() >= TriggerStages || after < 0 || after >= stages.size() || _session->is_working())
        return;
    // The list keeps the focus, so it stays put (hold_scroll_anchor()) and
    // its Insert and Delete keys go on working.
    _stage_list->setFocus();
    stages.insert(after + 1, ControlStage());
    set_control_stages(stages);
    select_stage(after + 1);
}

void TriggerDock::remove_stage(int stage)
{
    commit_typed_durations();
    auto stages = control_trigger().stages;
    if (stages.size() <= 1 || stage < 0 || stage >= stages.size() || _session->is_working())
        return;
    _stage_list->setFocus();
    stages.remove(stage);
    set_control_stages(stages);
    select_stage(std::min(stage, (int)stages.size() - 1));
}

void TriggerDock::select_stage(int stage)
{
    if (!_stage_pages || stage < 0 || stage >= _stage_page_list.size())
        return;
    _stage_pages->setCurrentIndex(stage);
    QString title = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ACC_STAGE_TAB), "Stage %1");
    _stage_box->setTitle(title.arg(stage + 1));
    if (_stage_list->currentRow() != stage && stage < _stage_list->count()) {
        const QSignalBlocker blocker(_stage_list);
        _stage_list->setCurrentRow(stage);
    }
    refresh_grids();
    update_bus_editor();
}

void TriggerDock::update_grid_rows()
{
    if (!_stage_grid)
        return;
    // The channels that can trigger, in channel order: enabled, on the
    // master when stacking, and within the trigger's channel count.
    QVector<int> channels = trigger_channels().values().toVector();
    std::sort(channels.begin(), channels.end());
    const QMap<int, QString> names = channel_names();
    const QStringList legend = legend_lines();
    _stage_grid->set_titles({bus_text("IDS_DLG_BUS_PATTERN0", "Pattern 1"), bus_text("IDS_DLG_BUS_PATTERN1", "Pattern 2")});
    _stage_grid->set_rows(channels, names, legend);
    _serial_grid->set_rows(channels, names, legend);
    _serial_grid->setAccessibleName(_serial_flag_tabs->tabText(_serial_flag_tabs->currentIndex()));
    // The data channel by number and name, "5: SDA".
    for (int i = 0; i < _serial_data_comboBox->count(); i++) {
        const QString name = names.value(i);
        _serial_data_comboBox->setItemText(i, name.isEmpty() || name == QString::number(i) ? QString::number(i) :
            bus_text("IDS_DLG_TRIG_ITEM", "%1: %2").arg(QString::number(i), name));
    }
    refresh_grids();
    update_tab_order();
}

void TriggerDock::refresh_grids()
{
    if (!_stage_grid || !_serial_grid)
        return;
    auto pattern = [](PopupLineEdit *low, PopupLineEdit *high) {
        auto p = trigger::decode_stage_pattern(low->text(), 0);
        if (high) {
            const auto upper = trigger::decode_stage_pattern(high->text(), 16);
            for (auto it = upper.cbegin(); it != upper.cend(); ++it)
                p.insert(it.key(), it.value());
        }
        return p;
    };
    const int stage = _stage_pages->currentIndex();
    if (stage >= 0 && stage < _value0_lineEdit_list.size()) {
        _stage_grid->set_codes(0, pattern(_value0_lineEdit_list.at(stage), ext32_field(_value0_ext32_lineEdit_list, stage)));
        _stage_grid->set_codes(1, pattern(_value1_lineEdit_list.at(stage), ext32_field(_value1_ext32_lineEdit_list, stage)));
    }
    const int flag = _serial_flag_tabs->currentIndex();
    _serial_grid->setAccessibleName(_serial_flag_tabs->tabText(flag));
    _serial_grid->set_column_name(_serial_flag_tabs->tabText(flag));
    if (flag == 0)
        _serial_grid->set_codes(0, pattern(_serial_start_lineEdit, _serial_start_ext32_lineEdit));
    else if (flag == 1)
        _serial_grid->set_codes(0, pattern(_serial_stop_lineEdit, _serial_stop_ext32_lineEdit));
    else
        _serial_grid->set_codes(0, pattern(_serial_edge_lineEdit, _serial_edge_ext32_lineEdit));
}

void TriggerDock::fit_stage_list()
{
    // Each row as tall as its text wrapped at the list's width (QListView
    // doesn't measure wrapped rows again when they change), and the list as
    // tall as its rows.
    const QFontMetrics fm(_stage_list->font());
    // The themes' item padding and the text's margins.
    const int pad = 6;
    // The + and x at the right end, and a gap before them.
    const int button = _stage_add_buttons.first()->sizeHint().width();
    const int gap = 4;
    const int reserve = 2 * button + gap + pad;
    static_cast<StageRowDelegate *>(_stage_delegate)->reserve = reserve;
    const int full = _stage_list->viewport()->width();
    const int width = std::max(50, full - 2 * pad - reserve);
    const int rows = _stage_list->count();
    int height = 2 * _stage_list->frameWidth();
    int top = 0;
    for (int row = 0; row < rows; row++) {
        QListWidgetItem *item = _stage_list->item(row);
        const QRect text = fm.boundingRect(QRect(0, 0, width, 100000), Qt::TextWordWrap, item->text());
        const QSize size(full - 2 * pad, std::max(text.height(), button) + 2 * pad);
        if (item->sizeHint() != size)
            item->setSizeHint(size);
        // Level with the first line.
        const int y = top + pad + (fm.lineSpacing() - button) / 2;
        _stage_add_buttons.at(row)->move(full - pad - 2 * button - gap, y);
        _stage_remove_buttons.at(row)->move(full - pad - button, y);
        top += size.height();
        height += size.height();
    }
    // No + at the limit of 16, no x on the last stage left.
    for (int row = 0; row < _stage_add_buttons.size(); row++) {
        _stage_add_buttons.at(row)->resize(button, button);
        _stage_remove_buttons.at(row)->resize(button, button);
        _stage_add_buttons.at(row)->setVisible(row < rows && rows < TriggerStages);
        _stage_remove_buttons.at(row)->setVisible(row < rows && rows > 1);
    }
    if (_stage_list->height() != height)
        _stage_list->setFixedHeight(height);
}

void TriggerDock::normalize_serial_value()
{
    const int bits = std::max(1, _serial_bits_comboBox->currentText().toInt());
    QString text = _serial_value_lineEdit->text();
    // Positions 2 apart; the last Data bits positions count.
    for (int i = 0; i < TriggerProbes - bits; i++) {
        const int at = 2 * i;
        if (at < text.size() && text.at(at) != QLatin1Char('X'))
            text[at] = QLatin1Char('X');
    }
    if (text != _serial_value_lineEdit->text()) {
        _serial_value_lineEdit->setText(text);
        lineEdit_highlight(_serial_value_lineEdit);
    }
}

void TriggerDock::value_changed()
{
    PopupLineEdit* sc=dynamic_cast<PopupLineEdit*>(sender());
    if(sc != NULL) {
        for (int i = 0; i < TriggerProbes*2-1; i++) {
            if ((i >= sc->text().size()) || (i % 2 == 0 && sc->text().at(i) == ' ')) {
                sc->setText(sc->text().insert(i, 'X'));
                i++;
            }
        }
        sc->setText(sc->text().toUpper());
        lineEdit_highlight(sc);
    }
    update_summary();
}

void TriggerDock::device_updated()
{
    uint64_t hw_depth;
    bool stream = false;
    uint8_t maxRange;
    uint64_t sample_limits; 
    int mode = _session->get_device()->get_work_mode();
    bool ret;
    int ch_num;

    ret = _session->get_device()->get_config_uint64(SR_CONF_HW_DEPTH, hw_depth);

    if (ret) {
        if (mode == LOGIC) {
            _session->get_device()->get_config_bool(SR_CONF_STREAM, stream);
            sample_limits = _session->get_device()->get_sample_limit();

            _position_spinBox->setEnabled(!stream);
            _position_slider->setEnabled(!stream);

            if (stream)
                maxRange = 1;
            else if (hw_depth >= sample_limits)
                maxRange = DS_MAX_TRIG_PERCENT;
            else
                maxRange = ceil(hw_depth * DS_MAX_TRIG_PERCENT / sample_limits);
            
            _position_spinBox->setRange(MinTrigPosition, maxRange);
            _position_slider->setRange(MinTrigPosition, maxRange);
            _position_cap = maxRange < DS_MAX_TRIG_PERCENT && !stream ? maxRange : 0;

            if (_session->get_device()->is_virtual() || stream) {
                _simple_radioButton->setChecked(true);
                simple_trigger();
            }
        }
    }

    ret = _session->get_device()->get_config_int16(SR_CONF_TOTAL_CH_NUM, ch_num);
    if (!ret && _session->get_device()->is_file()) {
        // A capture file doesn't say how many channels its trigger had; its
        // channels do (a 32-channel analyzer's go past 15). This runs before
        // the file's trigger settings are restored.
        int highest = -1;
        for (auto signal : _session->get_signals()) {
            if (signal->signal_type() == SR_CHANNEL_LOGIC)
                highest = std::max(highest, signal->get_index());
        }
        ch_num = highest >= TriggerProbes ? 32 : TriggerProbes;
        ret = highest >= 0;
    }
    if (ret) { 
        if (ch_num != _cur_ch_num) {
            _cur_ch_num = ch_num;
            setup_adv_tab();
            retranslateUi();
        }
    }

    update_mode_availability();
    update_view();
}

bool TriggerDock::commit_trigger()
{
    commit_typed_durations();
    // trigger position update
    ds_trigger_set_pos(_position_slider->value());

    // trigger mode update
    if (_simple_radioButton->isChecked()) {
        ds_trigger_set_mode(SIMPLE_TRIGGER);
        return false;
    }
    else {
        const bool serial = _serial_radioButton->isChecked();
        ds_trigger_set_en(true);
        ds_trigger_set_mode(serial ? SERIAL_TRIGGER : ADV_TRIGGER);

        // trigger stage update; the stage count is the advanced trigger's
        ds_trigger_set_stage(serial ? 0 : stages_comboBox->currentText().toInt() - 1);

        // trigger value update
        if (!serial) {
            for (int i = 0; i < stages_comboBox->currentText().toInt(); i++) {
                QString value0_str, value1_str;
                if (_cur_ch_num == 32) {
                    value0_str = _value0_ext32_lineEdit_list.at(i)->text() + " " + _value0_lineEdit_list.at(i)->text();
                    value1_str = _value1_ext32_lineEdit_list.at(i)->text() + " " + _value1_lineEdit_list.at(i)->text();
                } else {
                    value0_str = _value0_lineEdit_list.at(i)->text();
                    value1_str = _value1_lineEdit_list.at(i)->text();
                }
                ds_trigger_stage_set_value(i, _cur_ch_num, value0_str.toLocal8Bit().data(),
                                                           value1_str.toLocal8Bit().data());
            }
        } else {
            // The serial trigger's settings are its own: the second pattern of
            // its clock and data stages is don't care, which is what reading
            // an untouched stage editor gave before. Stage edits used to leak
            // into it.
            const QString dont_care = "X X X X X X X X X X X X X X X X";
            QString start_str, stop_str, edge_str, comp_str;
            if (_cur_ch_num == 32) {
                start_str = _serial_start_ext32_lineEdit->text() + " " + _serial_start_lineEdit->text();
                stop_str = _serial_stop_ext32_lineEdit->text() + " " + _serial_stop_lineEdit->text();
                edge_str = _serial_edge_ext32_lineEdit->text() + " " + _serial_edge_lineEdit->text();
                comp_str = dont_care + " " + dont_care;
            } else {
                start_str = _serial_start_lineEdit->text();
                stop_str = _serial_stop_lineEdit->text();
                edge_str = _serial_edge_lineEdit->text();
                comp_str = dont_care;
            }
            ds_trigger_stage_set_value(0, _cur_ch_num, start_str.toLocal8Bit().data(),
                                                       stop_str.toLocal8Bit().data());
            ds_trigger_stage_set_value(1, _cur_ch_num, edge_str.toLocal8Bit().data(),
                                                       comp_str.toLocal8Bit().data());

            //_serial_data_comboBox
            const int data_channel = _serial_data_comboBox->currentIndex();
            QString channel = "X X X X X X X X X X X X X X X X";
            QString channel_ext32 = "X X X X X X X X X X X X X X X X";
            if (_cur_ch_num == 32) {
                if (data_channel < 16)
                    channel.replace(30 - 2*data_channel, 1, '0');
                else
                    channel_ext32.replace(30 - 2*(data_channel - 16), 1, '0');
            } else {
                channel.replace(30 - 2*data_channel, 1, '0');
            }
            ds_trigger_stage_set_value(2, TriggerProbes,
                                 channel.toLocal8Bit().data(),
                                 channel_ext32.toLocal8Bit().data());
            ds_trigger_stage_set_value(STriggerDataStage, TriggerProbes,
                                 _serial_value_lineEdit->text().toLocal8Bit().data(),
                                 dont_care.toLocal8Bit().data());
        }

        // trigger logic update; the serial trigger uses one stage with the
        // editor's defaults (And, not contiguous, no inversion)
        const int logic_stages = serial ? 1 : stages_comboBox->currentText().toInt();
        if (serial) {
            ds_trigger_stage_set_logic(0, TriggerProbes, 1);
            ds_trigger_stage_set_inv(0, TriggerProbes, 0, 0);
        }
        for (int i = 0; !serial && i < logic_stages; i++) {
            const char logic = (_contiguous_checkbox_list.at(i)->isChecked() << 1) +
                               _logic_comboBox_list.at(i)->currentIndex();
            ds_trigger_stage_set_logic(i, TriggerProbes,
                                 logic);
        }

        // trigger inv update
        for (int i = 0; !serial && i < logic_stages; i++) {
            ds_trigger_stage_set_inv(i, TriggerProbes,
                                 _inv0_comboBox_list.at(i)->currentIndex(),
                                 _inv1_comboBox_list.at(i)->currentIndex());
        }

        // trigger count update
        if (!serial) {
            for (int i = 0; i < stages_comboBox->currentText().toInt(); i++) {
                ds_trigger_stage_set_count(i, TriggerProbes,
                                           _count_spinBox_list.at(i)->value(),
                                           0);
            }
        } else {
            ds_trigger_stage_set_count(1, TriggerProbes,
                                       1,
                                       0);
            ds_trigger_stage_set_count(3, TriggerProbes,
                                       _serial_bits_comboBox->currentText().toInt() - 1,
                                       0);
        }
        return true;
    }
}

void TriggerDock::update_position_help()
{
    // The share of the capture before the trigger, as a time at the current
    // sample rate and duration; and, when the buffer limits it, that.
    QString help = bus_text("IDS_DLG_TRIG_POSITION_HELP", "Share of the capture recorded before the trigger.");
    const uint64_t rate = _session->cur_samplerate();
    const uint64_t samples = _session->cur_samplelimits();
    if (rate > 0 && samples > 0) {
        const int64_t before = samples / 100 * _position_slider->value() + samples % 100 * _position_slider->value() / 100;
        help += QLatin1Char('\n') + bus_text("IDS_DLG_TRIG_POSITION_TIME", "%1 % is %2 before the trigger.")
            .arg(_position_slider->value()).arg(view::Ruler::format_real_time(before, rate, false));
    }
    if (_position_cap > 0)
        help += QLatin1Char('\n') + bus_text("IDS_DLG_TRIG_POSITION_CAP",
            "At this sample rate and duration the device's memory allows at most %1 %.").arg(_position_cap);
    for (QWidget *w : {static_cast<QWidget *>(_position_label), static_cast<QWidget *>(_position_spinBox),
                       static_cast<QWidget *>(_position_slider)})
        w->setToolTip(help);
}

void TriggerDock::update_lock()
{
    // Start reads the trigger as set; the channel headers and the bus editor
    // already stay as they are while a capture runs. Loop mode captures
    // without a trigger.
    QString reason;
    if (_session->is_loop_mode())
        reason = bus_text("IDS_DLG_TRIGGER_LOOP", "The trigger can't be set in loop mode.");
    else if (_session->is_working())
        reason = bus_text("IDS_DLG_TRIGGER_BUSY", "The trigger can't be changed while a capture runs.");
    // The contents only, so the dock still scrolls to read the readback.
    _widget->setEnabled(reason.isEmpty());
    _lock_note->setText(reason);
    _lock_note->setVisible(!reason.isEmpty());
    // The note says why everything else is greyed out, so it keeps the
    // normal text colour.
    if (!reason.isEmpty())
        _lock_note->setStyleSheet(QStringLiteral("QLabel:disabled { color: %1; }")
            .arg(_widget->palette().color(QPalette::Active, QPalette::WindowText).name()));
}

void TriggerDock::update_view()
{
    update_lock();
    update_position_help();
    const int selected = _bus_combo->currentIndex();
    const void *source = selected >= 0 && selected < _buses.size() ? _buses.at(selected).source : nullptr;
    _buses = trigger::parallel_decoder_buses(*_session);
    {
        const QSignalBlocker blocker(_bus_combo);
        _bus_combo->clear();
        int selection = 0;
        for (int i = 0; i < _buses.size(); ++i) {
            const auto &bus = _buses.at(i);
            _bus_combo->addItem(bus_text("IDS_DLG_BUS_NAME", "%1 (%2 bits)").arg(bus.name).arg(bus.mapping.size()));
            if (bus.source == source)
                selection = i;
        }
        _bus_combo->setCurrentIndex(_buses.isEmpty() ? -1 : selection);
    }
    // A Parallel decoder added or removed brings the editor or the hint.
    update_bus_visibility();
    update_min_width();
    for (auto signal : _session->get_signals()) {
        auto logic = qobject_cast<view::LogicSignal *>(signal);
        if (logic) {
            connect(logic, SIGNAL(trigger_changed()), this, SLOT(on_simple_trigger_changed()), Qt::UniqueConnection);
            connect(logic, SIGNAL(text_changed()), this, SLOT(on_channel_renamed()), Qt::UniqueConnection);
        }
    }
    update_grid_rows();
    update_summary();
    update_bus_editor();
}

void TriggerDock::on_channel_renamed()
{
    // The grids, the readbacks and the data channel list name the channels.
    update_grid_rows();
    update_summary();
}

void TriggerDock::setup_bus_editor()
{
    _bus_group = new QGroupBox(_widget);
    _bus_combo = new DsComboBox(_bus_group);
    _bus_combo->setObjectName("parallelBus");
    _bus_combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    _bus_combo->setMinimumContentsLength(12);
    _bus_pattern_combo = new DsComboBox(_bus_group);
    _bus_pattern_combo->setObjectName("parallelBusPattern");
    _bus_pattern_combo->addItems({bus_text("IDS_DLG_BUS_PATTERN0", "Pattern 1"), bus_text("IDS_DLG_BUS_PATTERN1", "Pattern 2")});
    _bus_value = new QLineEdit(_bus_group);
    _bus_value->setObjectName("parallelBusValue");
    _bus_value->setAccessibleName(bus_text("IDS_DLG_BUS_VALUE", "Bus hex value"));
    _bus_apply = new QPushButton(_bus_group);
    _bus_apply->setObjectName("parallelBusApply");
    _bus_clear = new QPushButton(_bus_group);
    _bus_clear->setObjectName("parallelBusClear");
    _bus_target = new QLabel(_bus_group);
    // Names the stage the pattern selector beside it writes to.
    _bus_target->setBuddy(_bus_pattern_combo);
    _bus_status = new QLabel(_bus_group);
    _bus_status->setObjectName("parallelBusStatus");
    for (auto label : {_bus_target, _bus_status}) {
        label->setWordWrap(true);
        label->setTextFormat(Qt::PlainText);
    }
    _bus_hint = new QLabel(_widget);
    _bus_hint->setObjectName("parallelBusHint");
    _bus_hint->setWordWrap(true);
    _bus_hint->setTextFormat(Qt::PlainText);
    // Opens the Parallel decoder's options, where its channels are assigned.
    _bus_add = new QPushButton(_widget);
    _bus_add->setObjectName("parallelBusAdd");
    connect(_bus_add, &QPushButton::clicked, this, &TriggerDock::add_parallel_decoder);

    auto layout = new QGridLayout(_bus_group);
    layout->addWidget(_bus_combo, 0, 0, 1, 3);
    // The label takes the whole row when the pattern selector is hidden
    // (simple trigger).
    auto target_row = new QHBoxLayout();
    target_row->addWidget(_bus_target, 1);
    target_row->addWidget(_bus_pattern_combo, 0, Qt::AlignRight);
    layout->addLayout(target_row, 1, 0, 1, 3);
    layout->addWidget(_bus_value, 2, 0);
    layout->addWidget(_bus_apply, 2, 1);
    layout->addWidget(_bus_clear, 2, 2);
    layout->addWidget(_bus_status, BusStatusRow, 0, 1, 3, Qt::AlignTop);
    _bus_status->installEventFilter(this);
    layout->setColumnStretch(0, 1);

    connect(_bus_combo, SIGNAL(currentIndexChanged(int)), this, SLOT(update_bus_editor()));
    connect(_bus_pattern_combo, SIGNAL(currentIndexChanged(int)), this, SLOT(update_bus_editor()));
    connect(_bus_value, SIGNAL(textChanged(QString)), this, SLOT(update_bus_status()));
    connect(_bus_value, SIGNAL(returnPressed()), this, SLOT(apply_bus_value()));
    connect(_bus_apply, SIGNAL(clicked()), this, SLOT(apply_bus_value()));
    connect(_bus_clear, SIGNAL(clicked()), this, SLOT(clear_bus_value()));
    update_bus_metrics();
}

trigger::ChannelPattern TriggerDock::simple_pattern() const
{
    trigger::ChannelPattern pattern;
    for (auto signal : _session->get_signals()) {
        const auto logic = qobject_cast<view::LogicSignal *>(signal);
        if (!logic)
            continue;
        static const char symbols[] = {'X', 'R', '1', 'F', '0', 'C'};
        pattern.insert(logic->get_index(), QLatin1Char(symbols[logic->get_trig()]));
    }
    return pattern;
}

trigger::ChannelPattern TriggerDock::bus_target_pattern() const
{
    if (_simple_radioButton->isChecked())
        return simple_pattern();
    const int stage = _stage_pages->currentIndex();
    if (stage < 0 || stage >= _value0_lineEdit_list.size())
        return {};
    const bool second = _bus_pattern_combo->currentIndex() == 1;
    const auto &low = second ? _value1_lineEdit_list : _value0_lineEdit_list;
    const auto &high = second ? _value1_ext32_lineEdit_list : _value0_ext32_lineEdit_list;
    auto pattern = trigger::decode_stage_pattern(low.at(stage)->text(), 0);
    if (_cur_ch_num == 32 && stage < high.size()) {
        const auto upper = trigger::decode_stage_pattern(high.at(stage)->text(), 16);
        for (auto it = upper.cbegin(); it != upper.cend(); ++it)
            pattern.insert(it.key(), it.value());
    }
    return pattern;
}

QSet<int> TriggerDock::available_bus_channels() const
{
    QSet<int> channels;
    for (auto signal : _session->get_signals()) {
        if (signal->signal_type() == SR_CHANNEL_LOGIC && signal->enabled() &&
            signal->get_index() >= 0 && signal->get_index() < _cur_ch_num)
            channels.insert(signal->get_index());
    }
    return channels;
}

QSet<int> TriggerDock::untriggerable_bus_channels() const
{
    // While stacking, the secondary analyzers' channels can't be trigger sources.
    QSet<int> channels;
    for (auto signal : _session->get_signals()) {
        const auto logic = qobject_cast<view::LogicSignal *>(signal);
        if (logic && logic->enabled() && !logic->trigger_options_enabled())
            channels.insert(logic->get_index());
    }
    return channels;
}

QString TriggerDock::bus_partial_warning(const trigger::BusMapping &mapping,
    const QSet<int> &untriggerable) const
{
    const quint32 skipped = trigger::untriggerable_bus_bits(mapping, untriggerable);
    if (!skipped)
        return {};
    // The ignored bits by the analyzer they are on: "D8–D15 on A2".
    QMap<int, quint32> by_analyzer;
    for (int bit = 0; bit < mapping.size() && bit < 32; bit++) {
        if ((skipped >> bit) & 1)
            by_analyzer[mapping.at(bit) / LogicStackingChannelsPerAnalyzer + 1] |= quint32(1) << bit;
    }
    QStringList parts;
    for (auto it = by_analyzer.cbegin(); it != by_analyzer.cend(); ++it)
        parts.push_back(bus_text("IDS_DLG_BUS_BITS_ON", "%1 on A%2").arg(trigger::bus_bit_names(it.value())).arg(it.key()));
    return bus_text("IDS_DLG_BUS_PARTIAL",
        "Only A1, the master analyzer, can trigger, so the trigger ignores %1 and fires regardless of their levels. "
        "The hex value shows 0 for ignored bits.").arg(parts.join(QStringLiteral(", ")));
}

QString TriggerDock::bus_value_error(trigger::BusValueError error) const
{
    using trigger::BusValueError;
    switch (error) {
    case BusValueError::None: return {};
    case BusValueError::EmptyBus: return bus_text("IDS_DLG_BUS_EMPTY", "Assign at least one data channel in the parallel decoder.");
    case BusValueError::InvalidHex: return bus_text("IDS_DLG_BUS_INVALID", "Enter a hexadecimal value, for example 0xA5.");
    case BusValueError::OutOfRange: return bus_text("IDS_DLG_BUS_RANGE", "The value is too large for this bus.");
    case BusValueError::UnmappedBit: return bus_text("IDS_DLG_BUS_UNMAPPED", "Unassigned bus bits must be zero, as in the decoder.");
    case BusValueError::UnavailableChannel: return bus_text("IDS_DLG_BUS_UNAVAILABLE", "A mapped channel is disabled or unavailable in the current device mode.");
    case BusValueError::ConflictingBits: return bus_text("IDS_DLG_BUS_CONFLICT", "Two bus bits require different levels on the same channel.");
    case BusValueError::NoTriggerChannel: return bus_text("IDS_DLG_BUS_NO_TRIGGER", "All of this bus's channels are on secondary analyzers, which can't trigger.");
    }
    return {};
}

QString TriggerDock::bus_value_error(trigger::BusValueError error, const trigger::BusMapping &mapping,
                                     const QString &text) const
{
    using trigger::BusValueError;
    const QMap<int, QString> names = channel_names();
    // The channel's number, and its name when it has another ("16 (D0)").
    auto channel_name = [&](int channel) {
        const QString name = names.value(channel);
        return name.isEmpty() || name == QString::number(channel) ? QString::number(channel) :
            QStringLiteral("%1 (%2)").arg(channel).arg(name);
    };
    QString digits = text.trimmed();
    if (digits.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive))
        digits = digits.mid(2);
    bool ok = false;
    const quint64 value = digits.toULongLong(&ok, 16);
    const int bits = std::min((int)mapping.size(), 64);
    switch (error) {
    case BusValueError::UnmappedBit:
        for (int bit = 0; ok && bit < bits; bit++) {
            if (((value >> bit) & 1) && mapping.at(bit) < 0)
                return bus_text("IDS_DLG_BUS_UNMAPPED_BIT", "D%1 isn't assigned in the decoder, so it must be 0.").arg(bit);
        }
        break;
    case BusValueError::UnavailableChannel: {
        const QSet<int> available = available_bus_channels();
        const QSet<int> untriggerable = untriggerable_bus_channels();
        for (int bit = 0; bit < bits; bit++) {
            const int channel = mapping.at(bit);
            if (channel >= 0 && !available.contains(channel) && !untriggerable.contains(channel))
                return bus_text("IDS_DLG_BUS_UNAVAILABLE_CH",
                    "D%1 is on channel %2, which is disabled or unavailable in the current device mode.")
                    .arg(bit).arg(channel_name(channel));
        }
        break;
    }
    case BusValueError::ConflictingBits:
        for (int a = 0; ok && a < bits; a++) {
            for (int b = a + 1; b < bits; b++) {
                if (mapping.at(a) >= 0 && mapping.at(a) == mapping.at(b) &&
                    ((value >> a) & 1) != ((value >> b) & 1))
                    return bus_text("IDS_DLG_BUS_CONFLICT_CH", "D%1 and D%2 are both on channel %3 but need different levels.")
                        .arg(a).arg(b).arg(channel_name(mapping.at(a)));
            }
        }
        break;
    default:
        break;
    }
    return bus_value_error(error);
}

void TriggerDock::update_bus_editor()
{
    if (!_bus_group || _applying_bus)
        return;

    const bool simple = _simple_radioButton->isChecked();
    const int stage = _stage_pages->currentIndex();
    const bool stage_active = _adv_radioButton->isChecked() &&
        stage >= 0 && stage <= stages_comboBox->currentIndex();
    const bool idle = !_session->is_working() && !_session->is_loop_mode();
    const bool enabled = idle && _session->get_device()->get_work_mode() == LOGIC &&
        (simple || stage_active);
    _bus_group->setEnabled(!_buses.isEmpty());
    _bus_combo->setEnabled(enabled && !_buses.isEmpty());
    _bus_pattern_combo->setVisible(!simple);
    _bus_pattern_combo->setEnabled(enabled && !_buses.isEmpty());
    _bus_value->setEnabled(enabled && !_buses.isEmpty());
    if (simple) {
        _bus_target->setText(bus_text("IDS_DLG_BUS_SIMPLE", "Sets the simple trigger of the bus channels:"));
    } else if (stage_active) {
        // The pattern selector beside it names the pattern, and the stage
        // editor below shows its comparison and logic.
        // The stage number stays with the word before it when the line wraps.
        QString target = bus_text("IDS_DLG_BUS_STAGE_TARGET", "Sets the bus channels in stage %1:");
        target.replace(QStringLiteral(" %1"), QChar(0x00A0) + QStringLiteral("%1"));
        _bus_target->setText(target.arg(stage + 1));
    } else {
        _bus_target->setText(bus_text("IDS_DLG_BUS_SELECT_STAGE", "Select an active stage trigger."));
    }

    const QSignalBlocker blocker(_bus_value);
    _bus_value->clear();
    _bus_value->setPlaceholderText(bus_text("IDS_DLG_BUS_CUSTOM", "Mixed"));
    const int selected = _bus_combo->currentIndex();
    if (selected >= 0 && selected < _buses.size()) {
        const auto &mapping = _buses.at(selected).mapping;
        quint32 value;
        if (trigger::read_bus_value(mapping, bus_target_pattern(), untriggerable_bus_channels(), value))
            _bus_value->setText(bus_hex(value, mapping.size()));
    }
    update_bus_status();
}

void TriggerDock::set_bus_status(const QString &message, const QString &warning, BusStatus kind)
{
    // The warning goes first so it stays in place while the message changes.
    const QString text = warning.isEmpty() || message.isEmpty() ?
        warning + message : warning + QLatin1Char('\n') + message;
    _bus_status->setText(text);
    // An error in the Field Error red of the search dialog; a value that
    // can't be taken marks the field as well.
    _bus_status->setStyleSheet(kind == BusStatus::Message ? QString() : QString::fromLatin1(ErrorLabelStyle));
    _bus_value->setStyleSheet(kind == BusStatus::ValueError ? QString::fromLatin1(ErrorFieldStyle) : QString());
    // Screen readers get it with the value field, where the focus is.
    _bus_value->setAccessibleDescription(text);
}

void TriggerDock::update_bus_status()
{
    if (!_bus_group || _applying_bus)
        return;
    _bus_apply->setEnabled(false);
    _bus_clear->setEnabled(false);
    if (_buses.isEmpty()) {
        set_bus_status(bus_text("IDS_DLG_BUS_CONFIGURE", "Configure a Parallel decoder to enter a bus trigger value."));
        return;
    }
    if (!_bus_value->isEnabled()) {
        set_bus_status(_session->is_working() || _session->is_loop_mode() ?
            bus_text("IDS_DLG_BUS_ACQUIRING", "Bus trigger editing is unavailable during acquisition.") :
            bus_text("IDS_DLG_BUS_TARGET", "Bus values apply to simple triggers and active stage patterns."));
        return;
    }
    const int selected = _bus_combo->currentIndex();
    if (selected < 0 || selected >= _buses.size())
        return;
    const auto &mapping = _buses.at(selected).mapping;
    const auto available = available_bus_channels();
    const auto untriggerable = untriggerable_bus_channels();
    trigger::ChannelPattern assignments;
    const auto mapping_error = trigger::compile_bus_value(mapping,
        QStringLiteral("0"), available, untriggerable, assignments);
    if (mapping_error != trigger::BusValueError::None) {
        set_bus_status(bus_value_error(mapping_error, mapping, QStringLiteral("0")), QString(), BusStatus::Error);
        return;
    }
    const QString warning = bus_partial_warning(mapping, untriggerable);
    // Clearing depends only on the mapping, never on the text in the value field.
    _bus_clear->setEnabled(true);
    const auto current = bus_target_pattern();
    bool all_dont_care = true;
    for (auto it = assignments.cbegin(); it != assignments.cend(); ++it)
        all_dont_care &= current.value(it.key()) == QLatin1Char('X');
    // An emptied field shows what the bits are now: their value if they
    // read as one, else whether they are all don't care.
    quint32 readable_value;
    const bool readable = !all_dont_care && trigger::read_bus_value(mapping, current, untriggerable, readable_value);
    _bus_value->setPlaceholderText(all_dont_care ? bus_text("IDS_DLG_BUS_DONT_CARE", "Don't care") :
        readable ? bus_hex(readable_value, mapping.size()) : bus_text("IDS_DLG_BUS_CUSTOM", "Mixed"));
    const auto error = trigger::compile_bus_value(mapping,
        _bus_value->text(), available, untriggerable, assignments);
    if (error != trigger::BusValueError::None) {
        if (_bus_value->text().isEmpty()) {
            // The help is for bits the field can't show as a value (edges, or
            // levels mixed with don't care), not for a field emptied to type.
            set_bus_status(all_dont_care || readable ? QString() :
                bus_text("IDS_DLG_BUS_CUSTOM_HELP", "Current bits contain edges or don't-care values. Enter hex to replace them with levels."),
                warning);
        }
        else
            set_bus_status(bus_value_error(error, mapping, _bus_value->text()), warning, BusStatus::ValueError);
        return;
    }
    int replaced_edges = 0;
    for (auto it = assignments.cbegin(); it != assignments.cend(); ++it) {
        if (QStringLiteral("RFC").contains(current.value(it.key())))
            ++replaced_edges;
    }
    QString edges;
    if (replaced_edges == 1)
        edges = bus_text("IDS_DLG_BUS_EDGES_ONE", "Replaces 1 edge condition on a data channel with a level.");
    else if (replaced_edges > 1)
        edges = bus_text("IDS_DLG_BUS_EDGES", "Replaces %1 edge conditions on data channels with levels.").arg(replaced_edges);
    // Only when the value would change the trigger: after Apply, or when the
    // value read back is the one entered, there is nothing to apply.
    bool changes = false;
    for (auto it = assignments.cbegin(); it != assignments.cend(); ++it)
        changes |= current.value(it.key(), QLatin1Char('X')) != it.value();
    _bus_apply->setEnabled(changes);
    // After Apply, say it took, as long as the value and its target stay.
    if (edges.isEmpty() && !changes && !_bus_applied.isEmpty() && _bus_applied == bus_applied_key())
        edges = bus_text("IDS_DLG_BUS_APPLIED", "Bus channels set to %1.").arg(_bus_value->text());
    set_bus_status(edges, warning);
}

void TriggerDock::apply_bus_value()
{
    change_bus_pattern(false);
}

void TriggerDock::clear_bus_value()
{
    change_bus_pattern(true);
}

void TriggerDock::change_bus_pattern(bool clear)
{
    // Revalidate at the action boundary, including mappings changed while the editor was open.
    if (_session->is_working() || _session->is_loop_mode() || !_bus_value->isEnabled())
        return;
    const int selected = _bus_combo->currentIndex();
    if (selected < 0 || selected >= _buses.size())
        return;
    const auto bus = _buses.at(selected);
    const auto current_buses = trigger::parallel_decoder_buses(*_session);
    bool found = false;
    for (const auto &current : current_buses)
        found |= current.source == bus.source && current.mapping == bus.mapping;
    if (!found) {
        update_view();
        _bus_value->clear();
        _bus_apply->setEnabled(false);
        _bus_clear->setEnabled(false);
        set_bus_status(bus_text("IDS_DLG_BUS_CHANGED", "The bus mapping changed. Check the decoder channels and try again."),
                       QString(), BusStatus::Error);
        return;
    }
    trigger::ChannelPattern assignments;
    const auto untriggerable = untriggerable_bus_channels();
    const auto error = trigger::compile_bus_value(bus.mapping, clear ? QStringLiteral("0") : _bus_value->text(),
        available_bus_channels(), untriggerable, assignments);
    if (error != trigger::BusValueError::None) {
        set_bus_status(bus_value_error(error, bus.mapping, clear ? QStringLiteral("0") : _bus_value->text()),
            error == trigger::BusValueError::NoTriggerChannel ? QString() : bus_partial_warning(bus.mapping, untriggerable),
            clear ? BusStatus::Error : BusStatus::ValueError);
        _bus_apply->setEnabled(false);
        if (clear)
            _bus_clear->setEnabled(false);
        return;
    }
    if (clear) {
        for (auto it = assignments.begin(); it != assignments.end(); ++it)
            it.value() = QLatin1Char('X');
    }
    {
        const QScopedValueRollback<bool> applying(_applying_bus, true);
        if (_simple_radioButton->isChecked()) {
            for (auto signal : _session->get_signals()) {
                auto logic = qobject_cast<view::LogicSignal *>(signal);
                if (logic && assignments.contains(logic->get_index())) {
                    logic->set_trig(clear ? view::LogicSignal::NONTRIG :
                        assignments.value(logic->get_index()) == QLatin1Char('1') ?
                        view::LogicSignal::HIGTRIG : view::LogicSignal::LOWTRIG);
                }
            }
        } else {
            const int stage = _stage_pages->currentIndex();
            if (!_adv_radioButton->isChecked() || stage < 0 ||
                stage > stages_comboBox->currentIndex())
                return;
            const bool second = _bus_pattern_combo->currentIndex() == 1;
            const auto &low = second ? _value1_lineEdit_list : _value0_lineEdit_list;
            const auto &high = second ? _value1_ext32_lineEdit_list : _value0_ext32_lineEdit_list;
            auto field = low.at(stage);
            field->setText(trigger::patch_stage_pattern(field->text(), 0, assignments));
            lineEdit_highlight(field);
            if (_cur_ch_num == 32) {
                field = high.at(stage);
                field->setText(trigger::patch_stage_pattern(field->text(), 16, assignments));
                lineEdit_highlight(field);
            }
        }
    }
    update_bus_editor();
    if (!clear) {
        _bus_applied = bus_applied_key();
        update_bus_status();
    }
    update_summary();
    emit trigger_changed();
}

QString TriggerDock::bus_applied_key() const
{
    // The bus, what the value applies to (the simple trigger, or a stage's
    // pattern) and the value.
    const int target = _simple_radioButton->isChecked() ? -1 :
        _stage_pages->currentIndex() * 2 + _bus_pattern_combo->currentIndex();
    return QStringLiteral("%1|%2|%3").arg(_bus_combo->currentIndex()).arg(target).arg(_bus_value->text());
}

void TriggerDock::on_simple_trigger_changed()
{
    // Any other trigger edit makes Clear all clear again.
    if (!_clearing_all)
        _cleared_triggers.clear();
    update_summary();
    if (_applying_bus)
        return;
    update_bus_editor();
}

void TriggerDock::clear_all_triggers()
{
    if (_session->is_working())
        return;
    // Undo puts back what Clear all removed; the next trigger edit forgets it.
    const bool undo = !_cleared_triggers.isEmpty();
    QMap<int, int> previous;
    {
        const QScopedValueRollback<bool> applying(_applying_bus, true);
        const QScopedValueRollback<bool> clearing(_clearing_all, true);
        for (auto signal : _session->get_signals()) {
            auto logic = qobject_cast<view::LogicSignal *>(signal);
            if (!logic)
                continue;
            if (undo) {
                logic->set_trig(_cleared_triggers.value(logic->get_index(), view::LogicSignal::NONTRIG));
            } else {
                if (logic->get_trig() != view::LogicSignal::NONTRIG)
                    previous.insert(logic->get_index(), logic->get_trig());
                logic->set_trig(view::LogicSignal::NONTRIG);
            }
        }
    }
    _cleared_triggers = previous;
    update_bus_editor();
    update_summary();
    emit trigger_changed();
}

QStringList TriggerDock::legend_lines() const
{
    // One translated string, so the legend, the field tooltips, the header
    // glyph tooltips and the summary all name the codes the same way.
    return QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SERIAL_NOTE_LABEL),
        "X: Don't care\n0: Low level\n1: High level\nR: Rising edge\nF: Falling edge\nC: Rising or falling edge"))
        .split(QLatin1Char('\n'));
}

QWidget *TriggerDock::make_legend(QWidget *parent)
{
    // Levels beside edges (X | R, 0 | F, 1 | C), each code beside its
    // meaning. The meanings wrap, the long edge ones first, rather than widen
    // the page past its pattern fields. One font for both, so a code and its
    // meaning share a baseline (the space-padded columns needed the
    // fixed-width one).
    QWidget *legend = new QWidget(parent);
    // Dark and Frappé paint any QFrame 3px high or wide grey (a separator
    // rule); a label laid out hidden can match it.
    legend->setStyleSheet("QLabel { background: transparent; }");
    QGridLayout *grid = new QGridLayout(legend);
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setHorizontalSpacing(6);
    grid->setVerticalSpacing(0);
    // In the channel header's order, read row by row (R 1 / F 0 / C X):
    // edges in one column, levels in the other.
    static const int order[] = {3, 2, 4, 1, 5, 0};
    const int count = std::min(6, (int)legend_lines().size());
    for (int slot = 0; slot < count; slot++) {
        const int i = order[slot];
        QLabel *code = new QLabel(legend);
        QLabel *meaning = new QLabel(legend);
        // Both wrap, though a code never needs to, so Qt measures and draws
        // them alike and a code lines up with its meaning's first line. No
        // top alignment for the text: Qt pads a top-aligned label's text
        // from the top (8px at the default size), which spread the rows.
        for (auto label : {code, meaning}) {
            label->setTextFormat(Qt::PlainText);
            label->setWordWrap(true);
        }
        const int column = slot % 2 == 0 ? 0 : 2;
        // The gap between the two columns.
        if (column > 0)
            code->setContentsMargins(10, 0, 0, 0);
        grid->addWidget(code, slot / 2, column, Qt::AlignLeft | Qt::AlignTop);
        grid->addWidget(meaning, slot / 2, column + 1, Qt::AlignTop);
        _legend_entries.push_back({code, meaning, i});
    }
    // Spare width goes to the edges' meanings, the long ones.
    grid->setColumnStretch(1, 1);
    return legend;
}

void TriggerDock::update_legends()
{
    const QStringList lines = legend_lines();
    for (const auto &entry : _legend_entries) {
        QString code, meaning;
        if (entry.line < lines.size())
            split_legend_line(lines.at(entry.line), code, meaning);
        entry.code->setText(code);
        entry.meaning->setText(meaning);
    }
}

QMap<int, QString> TriggerDock::channel_names() const
{
    QMap<int, QString> names;
    for (auto signal : _session->get_signals()) {
        if (auto logic = qobject_cast<view::LogicSignal *>(signal))
            names.insert(logic->get_index(), logic->get_name());
    }
    return names;
}

TriggerDock::ConditionItems TriggerDock::condition_items(const trigger::ChannelPattern &pattern) const
{
    // The legend names the codes, so the readback says what the editors show.
    const QString codes = QStringLiteral("X01RFC");
    const QStringList lines = legend_lines();
    const QMap<int, QString> names = channel_names();
    auto item = [&](int channel, QChar code) {
        QString letter, meaning;
        const int line = codes.indexOf(code);
        if (line >= 0 && line < lines.size())
            split_legend_line(lines.at(line), letter, meaning);
        return bus_text("IDS_DLG_TRIG_ITEM", "%1: %2")
            .arg(names.value(channel, QString::number(channel)), meaning);
    };

    ConditionItems items;
    // The edges first: they decide when it fires.
    for (auto it = pattern.cbegin(); it != pattern.cend(); ++it) {
        if (QStringLiteral("RFC").contains(it.value()))
            items.edges.push_back(item(it.key(), it.value()));
    }
    // A bus whose channels all have levels is its value, as the bus editor
    // shows it. (Bits on secondary analyzers can't trigger and don't count.)
    const QSet<int> untriggerable = untriggerable_bus_channels();
    QSet<int> as_bus;
    for (const auto &bus : _buses) {
        bool levels = false;
        bool taken = false;
        for (int channel : bus.mapping) {
            if (channel < 0 || untriggerable.contains(channel))
                continue;
            levels |= QStringLiteral("01").contains(pattern.value(channel, QLatin1Char('X')));
            taken |= as_bus.contains(channel);
        }
        quint32 value;
        if (!levels || taken || !trigger::read_bus_value(bus.mapping, pattern, untriggerable, value))
            continue;
        for (int channel : bus.mapping) {
            if (channel >= 0)
                as_bus.insert(channel);
        }
        items.levels.push_back(unbroken(bus_text("IDS_DLG_TRIG_BUS", "%1 = %2"))
            .arg(bus.name, bus_hex(value, bus.mapping.size())));
    }
    for (auto it = pattern.cbegin(); it != pattern.cend(); ++it) {
        if (QStringLiteral("01").contains(it.value()) && !as_bus.contains(it.key()))
            items.levels.push_back(item(it.key(), it.value()));
    }
    return items;
}

QString TriggerDock::conditions_phrase(const ConditionItems &items, bool all) const
{
    QStringList edges = items.edges;
    QStringList levels = items.levels;
    int more = 0;
    const int total = edges.size() + levels.size();
    if (!all && total > 4) {
        // Levels go before edges.
        more = total - 3;
        while (edges.size() + levels.size() > 3)
            (levels.isEmpty() ? edges : levels).removeLast();
    }
    const QString comma = QStringLiteral(", ");
    auto with_more = [&](const QString &list) {
        return more ? bus_text("IDS_DLG_TRIG_MORE", "%1 and %2 more").arg(list).arg(more) : list;
    };
    if (edges.isEmpty() || levels.isEmpty())
        return with_more((edges.isEmpty() ? levels : edges).join(comma));
    return bus_text("IDS_DLG_TRIG_WHILE", "%1 while %2").arg(edges.join(comma), with_more(levels.join(comma)));
}

QString TriggerDock::pattern_phrase(const trigger::ChannelPattern &pattern, bool negated, bool all) const
{
    const ConditionItems items = condition_items(pattern);
    // Without conditions a pattern is all don't care, which every sample matches.
    const QString phrase = items.isEmpty() ? bus_text("IDS_DLG_TRIG_ANY", "any sample")
                                           : conditions_phrase(items, all);
    return negated ? bus_text("IDS_DLG_TRIG_NOT", "anything but (%1)").arg(phrase) : phrase;
}

QString TriggerDock::stage_phrase(int i, bool all, bool *never) const
{
    const auto p0 = read_pattern(_value0_lineEdit_list.at(i), ext32_field(_value0_ext32_lineEdit_list, i));
    const auto p1 = read_pattern(_value1_lineEdit_list.at(i), ext32_field(_value1_ext32_lineEdit_list, i));
    const bool not0 = _inv0_comboBox_list.at(i)->currentIndex() == 1;
    const bool not1 = _inv1_comboBox_list.at(i)->currentIndex() == 1;
    const bool either = _logic_comboBox_list.at(i)->currentIndex() == 0;
    // A pattern without conditions matches every sample. Set to "doesn't
    // match" it matches none: the hardware inverts the whole pattern's match
    // (DSLogic-hdl, trigger.v), not each channel's. Such a pattern adds
    // nothing to And with "matches", or to Or with "doesn't match"; the
    // other way round it decides the stage alone.
    const bool always0 = p0.isEmpty() && !not0, none0 = p0.isEmpty() && not0;
    const bool always1 = p1.isEmpty() && !not1, none1 = p1.isEmpty() && not1;
    const QString differs = bus_text("IDS_DLG_TRIG_DIFFERS", "doesn't match");
    QString what;
    bool impossible = false;
    if (either ? none0 && none1 : none0 || none1) {
        impossible = true;
        what = none0 && none1 ?
            bus_text("IDS_DLG_TRIG_NEVER_BOTH", "no sample: both patterns are set to \u201c%1\u201d but have no conditions").arg(differs) :
            bus_text("IDS_DLG_TRIG_NEVER", "no sample: Pattern %1 is set to \u201c%2\u201d but has no conditions")
                .arg(none0 ? 1 : 2).arg(differs);
    } else if (either && (always0 || always1)) {
        what = bus_text("IDS_DLG_TRIG_ANY", "any sample");
    } else if (either ? none1 : always1) {
        what = pattern_phrase(p0, not0, all);
    } else if (either ? none0 : always0) {
        what = pattern_phrase(p1, not1, all);
    } else {
        what = (either ? bus_text("IDS_DLG_TRIG_EITHER", "(%1) or (%2)")
                       : bus_text("IDS_DLG_TRIG_BOTH", "(%1) and (%2)"))
            .arg(pattern_phrase(p0, not0, all), pattern_phrase(p1, not1, all));
    }
    if (never)
        *never = impossible;
    if (impossible)
        return what;
    const int count = std::max(1, _count_spinBox_list.at(i)->value());
    if (count > 1) {
        const uint64_t rate = next_sample_rate();
        if (!_contiguous_checkbox_list.at(i)->isChecked())
            what = bus_text("IDS_DLG_TRIG_TIMES", "%1, %2 times").arg(what).arg(count);
        else if (rate == 0)
            what = bus_text("IDS_DLG_TRIG_IN_A_ROW", "%1, for %2 samples in a row").arg(what).arg(count);
        else
            what = bus_text("IDS_DLG_TRIG_IN_A_ROW_TIME", "%1, for %2 samples (%3) in a row")
                .arg(what).arg(count).arg(view::Ruler::format_real_time(count, rate, false));
    }
    return what;
}

void TriggerDock::set_sample_rate_source(std::function<uint64_t()> source)
{
    _sample_rate_source = source;
    update_summary();
}

uint64_t TriggerDock::next_sample_rate() const
{
    return _sample_rate_source ? _sample_rate_source() : 0;
}

void TriggerDock::update_stage_durations()
{
    // The counter stays what it is when the sample rate changes; the time
    // follows. Without "in a row" the matches have no duration.
    const uint64_t rate = next_sample_rate();
    QString at_rate;
    if (rate > 0) {
        char *const s = sr_samplerate_string(rate);
        at_rate = bus_text("IDS_DLG_TRIG_AT_RATE", "at %1").arg(QString::fromUtf8(s));
        g_free(s);
    }
    for (int i = 0; i < _duration_lineEdit_list.size(); i++) {
        PopupLineEdit *field = _duration_lineEdit_list.at(i);
        const bool on = rate > 0 && _contiguous_checkbox_list.at(i)->isChecked();
        field->setEnabled(on);
        _duration_label_list.at(i)->setEnabled(on);
        _duration_rate_label_list.at(i)->setText(at_rate);
        _duration_rate_label_list.at(i)->setVisible(on);
        // Not while a time is being typed in. (setText() clears isModified.)
        if (!(field->hasFocus() && field->isModified()) || !on) {
            const int count = std::max(1, _count_spinBox_list.at(i)->value());
            field->setText(on ? view::Ruler::format_real_time(count, rate, false) : QString());
        }
    }
}

void TriggerDock::commit_duration(int stage)
{
    PopupLineEdit *field = _duration_lineEdit_list.at(stage);
    const uint64_t rate = next_sample_rate();
    PopupLineEdit *counter = _count_spinBox_list.at(stage);
    const auto shown = [&] {
        return view::Ruler::format_real_time(std::max(1, counter->value()), rate, false);
    };
    // Not isEnabled(): a capture locks the dock, and the focus leaving the
    // field then must not drop a time typed without Enter.
    if (rate == 0 || !_contiguous_checkbox_list.at(stage)->isChecked())
        return;
    // Left without an edit: what it shows may be from before a change of
    // sample rate, and the counter stays.
    if (!field->isModified()) {
        field->setText(shown());
        return;
    }
    // Both micro signs, and a decimal comma as the ruler writes it in some
    // languages.
    QString text = field->text().trimmed();
    text.replace(QChar(0x03BC), QLatin1Char('u')).replace(QChar(0x00B5), QLatin1Char('u'))
        .replace(QLatin1Char(','), QLatin1Char('.'));
    // The s may be left out after a prefix: 10n, 3u, 2m. (Not after M,
    // which would read as mega.)
    static const QRegularExpression prefix_only(QStringLiteral("[0-9.]\\s*[pnumPNU]$"));
    if (prefix_only.match(text).hasMatch())
        text.append(QLatin1Char('s'));
    search::TimeValue time;
    search::ErrorCode error = search::parse_time(text, time);
    if (error == search::ErrorCode::MissingUnit) {
        // A bare number is in the unit shown: 5 over "2µs" is 5 µs.
        static const QRegularExpression unit(QStringLiteral("[a-z]*s$"));
        QString current = shown();
        current.replace(QChar(0x03BC), QLatin1Char('u'));
        error = search::parse_time(text + unit.match(current).captured(0), time);
    }
    if (error == search::ErrorCode::None && time.value > 0) {
        // Whole samples, rounded up: matches that last at least that long.
        // The slack keeps 2 µs at 100 MHz at 200 samples, not 201.
        const double samples = time.samples ? time.value : time.value * (double)rate;
        const double count = std::ceil(samples - 1e-4);
        counter->setValue((int)std::min<double>(std::max(1.0, count), INT32_MAX));
    }
    // What the counter now is: the time rounded, or kept if it wasn't one.
    field->setText(shown());
}

void TriggerDock::commit_typed_durations()
{
    // Start and the stages' + and x buttons don't take the focus, so a time
    // typed without Enter would not reach the counter they read.
    for (int i = 0; i < _duration_lineEdit_list.size(); i++) {
        if (_duration_lineEdit_list.at(i)->isModified())
            commit_duration(i);
    }
}

QString TriggerDock::stages_readback(bool all) const
{
    const int stages = std::min(stages_comboBox->currentIndex() + 1, (int)_value0_lineEdit_list.size());
    if (stages == 1)
        return bus_text("IDS_DLG_TRIG_SUMMARY", "Triggers on %1.").arg(stage_phrase(0, all));
    QStringList lines;
    for (int i = 0; i < stages; i++) {
        QString stage = bus_text("IDS_DLG_TRIG_STAGE", "Stage %1 waits for %2.");
        stage.replace(QStringLiteral(" %1"), QChar(0x00A0) + QStringLiteral("%1"));
        lines.push_back(stage.arg(i + 1).arg(stage_phrase(i, all)));
    }
    lines.push_back(bus_text("IDS_DLG_TRIG_THEN", "Then the trigger fires."));
    return lines.join(QLatin1Char('\n'));
}

QString TriggerDock::serial_readback(bool all) const
{
    // As the hardware works: after the start condition, the data channel is
    // read on each clock condition into a shift register of Data Bits bits;
    // the trigger fires when it holds the Data Value's last Data Bits bits,
    // and the stop condition clears it.
    const bool ext32 = _cur_ch_num == 32;
    const auto start = read_pattern(_serial_start_lineEdit, ext32 ? _serial_start_ext32_lineEdit : nullptr);
    const auto stop = read_pattern(_serial_stop_lineEdit, ext32 ? _serial_stop_ext32_lineEdit : nullptr);
    const auto clock = read_pattern(_serial_edge_lineEdit, ext32 ? _serial_edge_ext32_lineEdit : nullptr);
    const int channel = _serial_data_comboBox->currentIndex();
    const QString data = channel_names().value(channel, QString::number(channel));
    QStringList lines;
    // A clock condition that is all don't care matches every sample.
    if (clock.isEmpty()) {
        if (start.isEmpty())
            lines.push_back(bus_text("IDS_DLG_SER_READ_EVERY", "Reads %1 on every sample.").arg(data));
        else
            lines.push_back(bus_text("IDS_DLG_SER_AFTER_EVERY", "After %1, reads %2 on every sample.")
                .arg(pattern_phrase(start, false, all), data));
    } else {
        const QString on = pattern_phrase(clock, false, all);
        if (start.isEmpty())
            lines.push_back(bus_text("IDS_DLG_SER_READ", "Reads %1 on each %2.").arg(data, on));
        else
            lines.push_back(bus_text("IDS_DLG_SER_AFTER", "After %1, reads %2 on each %3.")
                .arg(pattern_phrase(start, false, all), data, on));
    }

    // The value's last positions, the first bit read first; hex when that
    // reads well, binary otherwise.
    const int bits = std::max(1, _serial_bits_comboBox->currentText().toInt());
    const QString value = _serial_value_lineEdit->text().remove(QLatin1Char(' ')).toUpper().right(bits);
    bool binary_ok = false;
    const quint64 number = value.toULongLong(&binary_ok, 2);
    const QString shown = binary_ok && bits % 4 == 0 ? bus_hex(number, bits) : QStringLiteral("0b") + value;
    if (QString(value).remove(QLatin1Char('X')).isEmpty())
        lines.push_back(bus_text("IDS_DLG_SER_MATCH_ANY", "Triggers on any value read: the data value is all don't care."));
    else if (bits == 1)
        lines.push_back(bus_text("IDS_DLG_SER_MATCH_ONE", "Triggers when the last bit read is %1.").arg(shown));
    else
        lines.push_back(bus_text("IDS_DLG_SER_MATCH", "Triggers when the last %1 bits read are %2.")
            .arg(bits).arg(shown));
    if (!stop.isEmpty())
        lines.push_back(bus_text("IDS_DLG_SER_STOP", "Clears the bits read on %1.")
            .arg(pattern_phrase(stop, false, all)));
    return lines.join(QLatin1Char('\n'));
}

void TriggerDock::hold_scroll_anchor()
{
    // The readbacks above the controls grow and shrink as conditions change,
    // which moved a grid cell away from under the pointer. Keep the focused
    // control where it is on screen: note where it is now, before the
    // layouts move it, and scroll back by what they moved it.
    QWidget *focus = QApplication::focusWidget();
    if (!focus || !_widget->isAncestorOf(focus) || !isVisible())
        return;
    if (_scroll_anchor != focus || !_scroll_anchor_time.isValid() || _scroll_anchor_time.elapsed() > ScrollAnchorMs) {
        _scroll_anchor = focus;
        _scroll_anchor_y = focus->mapTo(viewport(), QPoint(0, 0)).y();
    }
    _scroll_anchor_time.start();
    QTimer::singleShot(0, this, &TriggerDock::restore_scroll_anchor);
}

void TriggerDock::restore_scroll_anchor()
{
    if (!_scroll_anchor || !_scroll_anchor_time.isValid() || _scroll_anchor_time.elapsed() > ScrollAnchorMs)
        return;
    const int moved = _scroll_anchor->mapTo(viewport(), QPoint(0, 0)).y() - _scroll_anchor_y;
    if (moved != 0)
        verticalScrollBar()->setValue(verticalScrollBar()->value() + moved);
}

void TriggerDock::update_summary()
{
    if (!_summary_row)
        return;
    hold_scroll_anchor();
    update_stage_durations();
    const bool simple = _simple_radioButton->isChecked();
    QString text;
    QString full;
    if (simple) {
        const ConditionItems items = condition_items(conditions_only(simple_pattern()));
        if (items.isEmpty()) {
            // Where conditions are set: the channel headers may be out of view,
            // or new to someone coming from another tool.
            text = full = QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_NONE), "No trigger: the capture starts at once."))
                + QLatin1Char(' ') + bus_text("IDS_DLG_TRIG_NONE_HINT", "Set conditions with the buttons beside each channel name.");
        } else {
            text = bus_text("IDS_DLG_TRIG_SUMMARY", "Triggers on %1.").arg(conditions_phrase(items, false));
            full = bus_text("IDS_DLG_TRIG_SUMMARY", "Triggers on %1.").arg(conditions_phrase(items, true));
        }
        const bool undo = !_cleared_triggers.isEmpty();
        _clear_all_button->setText(undo ? bus_text("IDS_DLG_TRIG_UNDO", "Undo") :
                                          bus_text("IDS_DLG_TRIG_CLEAR_ALL", "Clear all"));
        _clear_all_button->setToolTip(undo ?
            bus_text("IDS_DLG_TRIG_UNDO_HELP", "Put back the trigger conditions Clear all removed.") :
            bus_text("IDS_DLG_TRIG_CLEAR_ALL_HELP", "Remove every channel's trigger condition."));
        _clear_all_button->setEnabled((undo || !items.isEmpty()) && !_session->is_working());
    } else if (_serial_radioButton->isChecked()) {
        text = serial_readback(false);
        full = serial_readback(true);
    } else {
        // The stage list says it, one row per stage, the stage number first.
        const int stages = std::min(stages_comboBox->currentIndex() + 1, (int)_value0_lineEdit_list.size());
        const QSignalBlocker blocker(_stage_list);
        while (_stage_list->count() > stages)
            delete _stage_list->takeItem(_stage_list->count() - 1);
        while (_stage_list->count() < stages)
            _stage_list->addItem(QString());
        int never_stage = -1;
        for (int i = 0; i < stages; i++) {
            QListWidgetItem *item = _stage_list->item(i);
            bool never = false;
            const QString shown = QStringLiteral("%1\u2003%2").arg(i + 1).arg(stage_phrase(i, false, &never));
            const QString complete = stage_phrase(i, true);
            item->setText(shown);
            if (never && never_stage < 0)
                never_stage = i;
            item->setToolTip(complete);
            item->setData(Qt::AccessibleTextRole, bus_text("IDS_DLG_TRIG_STAGE", "Stage %1 waits for %2.").arg(i + 1).arg(complete));
        }
        _stage_list->setCurrentRow(std::max(0, _stage_pages->currentIndex()));
        fit_stage_list();
        // The line below says it in the error colour. (Not the row itself:
        // in the stylesheet themes a row with its own text colour loses the
        // selection colours, and hovered in Frappe its text.)
        if (never_stage >= 0) {
            _stage_then->setText(bus_text("IDS_DLG_TRIG_NEVER_FIRES",
                "The trigger never fires: stage %1 can't match any sample.").arg(never_stage + 1));
            _stage_then->setStyleSheet(QString::fromLatin1(ErrorLabelStyle));
        } else {
            _stage_then->setText(bus_text("IDS_DLG_TRIG_THEN", "Then the trigger fires."));
            _stage_then->setStyleSheet(QString());
        }
        text = full = stages_readback(true);
    }
    // Clear all clears the channel headers, which only the simple trigger
    // uses; the stage list carries the advanced readback.
    _clear_all_button->setVisible(simple);
    _copy_simple->setVisible(_adv_radioButton->isChecked() && !conditions_only(simple_pattern()).isEmpty());
    _summary_row->setVisible(!_adv_radioButton->isChecked());
    _summary_label->setText(text);
    // The whole list when the label shortens it; screen readers get it either way.
    _summary_label->setToolTip(full != text ? full : QString());
    _summary_label->setAccessibleDescription(full);
    // The serial readback takes the lines it needs.
    if (_serial_radioButton->isChecked())
        update_text_reserves();
}

QJsonObject TriggerDock::get_session()
{
    commit_typed_durations();
    QJsonObject trigSes;
    // Advanced and serial are both "advTriggerMode", told apart by the page,
    // as before there was a serial button.
    trigSes["advTriggerMode"] = !_simple_radioButton->isChecked();
    trigSes["triggerPos"] = _position_slider->value();
    trigSes["triggerStages"] = stages_comboBox->currentIndex();
    trigSes["triggerTab"] = _serial_radioButton->isChecked() ? int(SerialPage) : int(StagePage);

    for (int i = 0; i < stages_comboBox->count(); i++) {
        QString value0_str = "stageTriggerValue0" + QString::number(i);
        QString inv0_str = "stageTriggerInv0" + QString::number(i);
        QString value1_str = "stageTriggerValue1" + QString::number(i);
        QString inv1_str = "stageTriggerInv1" + QString::number(i);

        QString logic_str = "stageTriggerLogic" + QString::number(i);
        QString count_str = "stageTriggerCount" + QString::number(i);
        QString conti_str = "stageTriggerContiguous" + QString::number(i);

        trigSes[value0_str] = _value0_lineEdit_list.at(i)->text();
        trigSes[value1_str] = _value1_lineEdit_list.at(i)->text();
        trigSes[inv0_str] = _inv0_comboBox_list.at(i)->currentIndex();
        trigSes[inv1_str] = _inv1_comboBox_list.at(i)->currentIndex();

        trigSes[logic_str] = _logic_comboBox_list.at(i)->currentIndex();
        trigSes[count_str] = _count_spinBox_list.at(i)->value();
        trigSes[conti_str] = _contiguous_checkbox_list.at(i)->isChecked();

        if (_cur_ch_num == 32) {
            QString value0_ext32_str = "stageTriggerExt32Value0" + QString::number(i);
            QString value1_ext32_str = "stageTriggerExt32Value1" + QString::number(i);

            trigSes[value0_ext32_str] = _value0_ext32_lineEdit_list.at(i)->text();
            trigSes[value1_ext32_str] = _value1_ext32_lineEdit_list.at(i)->text();
        }
    }

    trigSes["serialTriggerStart"] = _serial_start_lineEdit->text();
    trigSes["serialTriggerStop"] = _serial_stop_lineEdit->text();
    trigSes["serialTriggerClock"] = _serial_edge_lineEdit->text();
    trigSes["serialTriggerChannel"] = _serial_data_comboBox->currentIndex();
    trigSes["serialTriggerData"] = _serial_value_lineEdit->text();
    trigSes["serialTriggerBits"] = _serial_bits_comboBox->currentIndex();

    if (_cur_ch_num == 32) {
        trigSes["serialTriggerExt32Start"] = _serial_start_ext32_lineEdit->text();
        trigSes["serialTriggerExt32Stop"] = _serial_stop_ext32_lineEdit->text();
        trigSes["serialTriggerExt32Clock"] = _serial_edge_ext32_lineEdit->text();
    }

    return trigSes;
}

void TriggerDock::set_session(QJsonObject ses)
{
    _position_slider->setValue(ses["triggerPos"].toDouble());
    stages_comboBox->setCurrentIndex(ses["triggerStages"].toDouble());
    // click() does nothing on a disabled button, so a session from a DSLogic
    // keeps the simple trigger on a device without the other ones.
    if (!ses["advTriggerMode"].toBool())
        _simple_radioButton->click();
    else if (ses["triggerTab"].toInt() == SerialPage)
        _serial_radioButton->click();
    else
        _adv_radioButton->click();

    for (int i = 0; i < stages_comboBox->count(); i++) {
        QString value0_str = "stageTriggerValue0" + QString::number(i);
        QString inv0_str = "stageTriggerInv0" + QString::number(i);
        QString value1_str = "stageTriggerValue1" + QString::number(i);
        QString inv1_str = "stageTriggerInv1" + QString::number(i);

        QString logic_str = "stageTriggerLogic" + QString::number(i);
        QString count_str = "stageTriggerCount" + QString::number(i);
        QString conti_str = "stageTriggerContiguous" + QString::number(i);

        _value0_lineEdit_list.at(i)->setText(ses[value0_str].toString());
        lineEdit_highlight(_value0_lineEdit_list.at(i));
        _value1_lineEdit_list.at(i)->setText(ses[value1_str].toString());
        lineEdit_highlight(_value1_lineEdit_list.at(i));
        _inv0_comboBox_list.at(i)->setCurrentIndex(ses[inv0_str].toDouble());
        _inv1_comboBox_list.at(i)->setCurrentIndex(ses[inv1_str].toDouble());

        _logic_comboBox_list.at(i)->setCurrentIndex(ses[logic_str].toDouble());
        // Older sessions keep an untouched counter as 0, which the hardware
        // takes as 1.
        _count_spinBox_list.at(i)->setValue(std::max(1, ses[count_str].toInt()));
        _contiguous_checkbox_list.at(i)->setChecked(ses[conti_str].toBool());

        if (_cur_ch_num == 32) {
            QString value0_ext32_str = "stageTriggerExt32Value0" + QString::number(i);
            QString value1_ext32_str = "stageTriggerExt32Value1" + QString::number(i);

            if (ses.contains(value0_ext32_str)) {
                _value0_ext32_lineEdit_list.at(i)->setText(ses[value0_ext32_str].toString());
                lineEdit_highlight(_value0_ext32_lineEdit_list.at(i));
            }
            if (ses.contains(value1_ext32_str)) {
                _value1_ext32_lineEdit_list.at(i)->setText(ses[value1_ext32_str].toString());
                lineEdit_highlight(_value1_ext32_lineEdit_list.at(i));
            }
        }
    }

    _serial_start_lineEdit->setText(ses["serialTriggerStart"].toString());
    lineEdit_highlight(_serial_start_lineEdit);
    _serial_stop_lineEdit->setText(ses["serialTriggerStop"].toString());
    lineEdit_highlight(_serial_stop_lineEdit);
    _serial_edge_lineEdit->setText(ses["serialTriggerClock"].toString());
    lineEdit_highlight(_serial_edge_lineEdit);
    _serial_data_comboBox->setCurrentIndex(ses["serialTriggerChannel"].toDouble());
    _serial_value_lineEdit->setText(ses["serialTriggerData"].toString());
    lineEdit_highlight(_serial_value_lineEdit);
    _serial_bits_comboBox->setCurrentIndex(ses["serialTriggerBits"].toDouble());

    if (_cur_ch_num == 32) {
        if (ses.contains("serialTriggerExt32Start")) {
            _serial_start_ext32_lineEdit->setText(ses["serialTriggerExt32Start"].toString());
            lineEdit_highlight(_serial_start_ext32_lineEdit);
        }
        if (ses.contains("serialTriggerExt32Stop")) {
            _serial_stop_ext32_lineEdit->setText(ses["serialTriggerExt32Stop"].toString());
            lineEdit_highlight(_serial_stop_ext32_lineEdit);
        }
        if (ses.contains("serialTriggerExt32Clock")) {
            _serial_edge_ext32_lineEdit->setText(ses["serialTriggerExt32Clock"].toString());
            lineEdit_highlight(_serial_edge_ext32_lineEdit);
        }
    }
    update_view();
}

void TriggerDock::setup_adv_tab()
{
    const QScopedValueRollback<bool> rebuilding(_applying_bus, true);

    while (_adv_pages->count() > 0) {
        QWidget *page = _adv_pages->widget(_adv_pages->count() - 1);
        _adv_pages->removeWidget(page);
        page->deleteLater();
    }

    _logic_comboBox_list.clear();
    _value0_lineEdit_list.clear();
    _count_spinBox_list.clear();
    _inv0_comboBox_list.clear();
    _value1_lineEdit_list.clear();
    _inv1_comboBox_list.clear();
    _contiguous_checkbox_list.clear();
    _count_exp_label_list.clear();
    _duration_label_list.clear();
    _duration_lineEdit_list.clear();
    _duration_rate_label_list.clear();
    _legend_entries.clear();
    _stage_page_list.clear();
    _pattern0_label_list.clear();
    _pattern1_label_list.clear();

    _value0_ext32_lineEdit_list.clear();
    _value1_ext32_lineEdit_list.clear();
    _fixed_font_widgets.clear();

    QFont font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    font.setPointSizeF(AppConfig::Instance().appOptions.fontSize);
    const bool ext32 = _cur_ch_num == 32;

    // The stage box: the selected stage's settings, then its conditions by
    // channel. The settings of all stages are kept, one page each; the
    // stage list above the bus editor picks the page.
    _stage_box = new QGroupBox(_widget);
    _stage_pages = new PageStack(_stage_box);
    _stage_grid = new ChannelGrid(_stage_box);
    auto stage_box_layout = new QVBoxLayout(_stage_box);
    stage_box_layout->addWidget(_stage_pages);
    stage_box_layout->addSpacing(10);
    stage_box_layout->addWidget(_stage_grid);
    connect(_stage_pages->stack(), SIGNAL(currentChanged(int)), this, SLOT(update_bus_editor()));

    const QString mask = "N N N N N N N N N N N N N N N N";
    QRegularExpression value_rx("[10XRFCxrfc ]+");
    QValidator *value_validator = new QRegularExpressionValidator(value_rx, _stage_box);

    // A pattern field: 16 positions, the highest channel first.
    auto make_field = [&](QWidget *parent) {
        auto field = new PopupLineEdit("X X X X X X X X X X X X X X X X", parent);
        field->setFont(font);
        _fixed_font_widgets.push_back(field);
        field->setValidator(value_validator);
        field->setMaxLength(TriggerProbes * 2 - 1);
        field->setInputMask(mask);
        field->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
        connect(field, SIGNAL(editingFinished()), this, SLOT(value_changed()));
        // The readback and the grids follow every keystroke, so they never
        // disagree with what Start arms (Start doesn't take the focus).
        connect(field, &QLineEdit::textChanged, this, [this] {
            update_summary();
            refresh_grids();
        });
        return field;
    };
    auto make_ruler = [&](const char *text, QWidget *parent) {
        auto ruler = new QLabel(text, parent);
        ruler->setFont(font);
        _fixed_font_widgets.push_back(ruler);
        return ruler;
    };

    for (int i = 0; i < TriggerStages; i++) {
        QWidget *page = new QWidget(_stage_pages);

        DsComboBox *logic = new DsComboBox(page);
        logic->addItem(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_OR), "Or"));
        logic->addItem(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_AND), "And"));
        logic->setCurrentIndex(1);
        _logic_comboBox_list.push_back(logic);

        PopupLineEdit *value0 = make_field(page);
        PopupLineEdit *value1 = make_field(page);
        _value0_lineEdit_list.push_back(value0);
        _value1_lineEdit_list.push_back(value1);
        PopupLineEdit *value0_high = nullptr;
        PopupLineEdit *value1_high = nullptr;
        if (ext32) {
            value0_high = make_field(page);
            value1_high = make_field(page);
            _value0_ext32_lineEdit_list.push_back(value0_high);
            _value1_ext32_lineEdit_list.push_back(value1_high);
        }
        connect(value0, SIGNAL(textChanged(QString)), this, SLOT(update_bus_editor()));
        connect(value1, SIGNAL(textChanged(QString)), this, SLOT(update_bus_editor()));
        if (ext32) {
            connect(value0_high, SIGNAL(textChanged(QString)), this, SLOT(update_bus_editor()));
            connect(value1_high, SIGNAL(textChanged(QString)), this, SLOT(update_bus_editor()));
        }

        // Each pattern's comparison beside its name: matches, or doesn't.
        DsComboBox *inv0 = new DsComboBox(page);
        DsComboBox *inv1 = new DsComboBox(page);
        for (auto combo : {inv0, inv1}) {
            combo->addItem(QString());
            combo->addItem(QString());
        }
        _inv0_comboBox_list.push_back(inv0);
        _inv1_comboBox_list.push_back(inv1);
        for (auto combo : {inv0, inv1, logic}) {
            connect(combo, SIGNAL(currentIndexChanged(int)), this, SLOT(update_bus_editor()));
            connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] { update_summary(); });
        }

        // An untouched counter reads as 0, which the hardware takes as 1.
        PopupLineEdit *count = new PopupLineEdit(page);
        count->set_number_mode(true);
        count->setRange(1, INT32_MAX);
        count->setValue(1);
        _count_spinBox_list.push_back(count);
        // Keys and the wheel step it without finishing the edit.
        connect(count, &QLineEdit::textChanged, this, [this] { update_summary(); });
        QLabel *count_label = new QLabel(page);
        count_label->setBuddy(count);
        _count_exp_label_list.push_back(count_label);
        QCheckBox *contiguous = new QCheckBox(page);
        contiguous->setStyleSheet(CheckBoxGap);
        connect(contiguous, &QCheckBox::toggled, this, [this] { update_summary(); });
        _contiguous_checkbox_list.push_back(contiguous);
        // Matches in a row as a time, at the next capture's sample rate;
        // a time typed in sets the counter (update_stage_durations()).
        QLabel *duration_label = new QLabel(page);
        PopupLineEdit *duration = new PopupLineEdit(page);
        duration_label->setBuddy(duration);
        QLabel *duration_rate = new QLabel(page);
        // Its room is kept while hidden, so ticking "in a row" moves nothing.
        QSizePolicy rate_policy = duration_rate->sizePolicy();
        rate_policy.setRetainSizeWhenHidden(true);
        duration_rate->setSizePolicy(rate_policy);
        _duration_label_list.push_back(duration_label);
        _duration_lineEdit_list.push_back(duration);
        _duration_rate_label_list.push_back(duration_rate);
        // Pages of an earlier setup go later; their fields may still send.
        connect(duration, &QLineEdit::editingFinished, this, [this, i, duration] {
            if (i < _duration_lineEdit_list.size() && _duration_lineEdit_list.at(i) == duration)
                commit_duration(i);
        });

        auto pattern0_label = new QLabel(page);
        auto pattern1_label = new QLabel(page);
        _pattern0_label_list.push_back(pattern0_label);
        _pattern1_label_list.push_back(pattern1_label);

        // The code key, each pattern as typed codes under its bit ruler with
        // its comparison, And/Or between the two patterns, then the counter.
        auto grid = new QGridLayout();
        grid->setVerticalSpacing(5);
        grid->setColumnStretch(0, 1);
        int row = 0;
        auto add_pattern = [&](QLabel *label, DsComboBox *inv, PopupLineEdit *high, PopupLineEdit *low) {
            auto title = new QHBoxLayout();
            title->setSpacing(5);
            title->addWidget(label);
            title->addWidget(inv);
            title->addStretch(1);
            grid->addLayout(title, row++, 0);
            if (high) {
                grid->addWidget(make_ruler("31 --------- 24 23 --------- 16", page), row++, 0);
                grid->addWidget(high, row++, 0);
            }
            grid->addWidget(make_ruler("15 ---------- 8 7 ----------- 0", page), row++, 0);
            grid->addWidget(low, row++, 0);
        };
        add_pattern(pattern0_label, inv0, value0_high, value0);
        auto logic_row = new QHBoxLayout();
        logic_row->addWidget(logic);
        logic_row->addStretch(1);
        grid->addLayout(logic_row, row++, 0);
        add_pattern(pattern1_label, inv1, value1_high, value1);
        grid->addItem(new QSpacerItem(0, 5), row++, 0);
        // The counter over its duration, the two fields lined up.
        auto count_grid = new QGridLayout();
        count_grid->setHorizontalSpacing(5);
        count_grid->setVerticalSpacing(5);
        count_grid->addWidget(count_label, 0, 0);
        count_grid->addWidget(count, 0, 1);
        count_grid->setColumnMinimumWidth(2, 5);
        count_grid->addWidget(contiguous, 0, 3);
        count_grid->addWidget(duration_label, 1, 0);
        count_grid->addWidget(duration, 1, 1);
        count_grid->addWidget(duration_rate, 1, 3);
        count_grid->setColumnStretch(4, 1);
        grid->addLayout(count_grid, row++, 0);

        auto page_layout = new QVBoxLayout(page);
        page_layout->setContentsMargins(0, 0, 0, 0);
        page_layout->addWidget(make_legend(page));
        page_layout->addSpacing(10);
        page_layout->addLayout(grid);
        _stage_page_list.push_back(page);
        _stage_pages->addWidget(page);
    }

    // The two patterns of the selected stage, by channel; a change goes into
    // the stage's typed codes, which Start reads.
    _stage_grid->on_set = [this](int column, int channel, QChar code) {
        const int stage = _stage_pages->currentIndex();
        if (stage < 0 || stage >= _value0_lineEdit_list.size())
            return;
        PopupLineEdit *low = (column == 0 ? _value0_lineEdit_list : _value1_lineEdit_list).at(stage);
        PopupLineEdit *high = ext32_field(column == 0 ? _value0_ext32_lineEdit_list : _value1_ext32_lineEdit_list, stage);
        PopupLineEdit *field = channel >= 16 ? high : low;
        if (!field)
            return;
        trigger::ChannelPattern change;
        change.insert(channel, code);
        field->setText(trigger::patch_stage_pattern(field->text(), channel >= 16 ? 16 : 0, change));
        lineEdit_highlight(field);
    };

    _serial_groupBox = new QGroupBox(_widget);
    _serial_groupBox->setContentsMargins(5, 15, 5, 5);
    // Not flat: the stylesheet themes draw a group box's border either way,
    // and the System theme needs it for a frame.
    _serial_groupBox->setFlat(false);
    _serial_groupBox->setStyleSheet("QGroupBox { margin-top: 0px; }");

    _serial_start_label = new QLabel(_serial_groupBox);
    _serial_start_lineEdit = make_field(_serial_groupBox);
    _serial_stop_label = new QLabel(_serial_groupBox);
    _serial_stop_lineEdit = make_field(_serial_groupBox);
    _serial_edge_label = new QLabel(_serial_groupBox);
    _serial_edge_lineEdit = make_field(_serial_groupBox);
    _serial_start_ext32_lineEdit = ext32 ? make_field(_serial_groupBox) : nullptr;
    _serial_stop_ext32_lineEdit = ext32 ? make_field(_serial_groupBox) : nullptr;
    _serial_edge_ext32_lineEdit = ext32 ? make_field(_serial_groupBox) : nullptr;

    _serial_data_label = new QLabel(_serial_groupBox);
    _serial_data_comboBox = new DsComboBox(_serial_groupBox);
    // "5: SDA": the channel by number and name; the number is its index.
    _serial_data_comboBox->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    _serial_data_comboBox->setMinimumContentsLength(5);
    for (int i = 0; i < _cur_ch_num; i++)
        _serial_data_comboBox->addItem(QString::number(i));

    _serial_value_label = new QLabel(_serial_groupBox);
    _serial_value_lineEdit = new PopupLineEdit("X X X X X X X X X X X X X X X X", _serial_groupBox);
    _serial_value_lineEdit->setFont(font);
    _fixed_font_widgets.push_back(_serial_value_lineEdit);
    _serial_value_lineEdit->setMaxLength(TriggerProbes * 2 - 1);
    _serial_value_lineEdit->setInputMask(mask);
    _serial_value_lineEdit->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    _serial_value_lineEdit->setValidator(new QRegularExpressionValidator(QRegularExpression("[10Xx ]+"), _serial_groupBox));

    // The value in hex, kept in step with the bits both ways, 0x as on the bus.
    _serial_hex_label = new QLabel(_serial_groupBox);
    _serial_hex_lineEdit = new PopupLineEdit("", _serial_groupBox);
    _serial_hex_lineEdit->setMaxLength(6);
    _serial_hex_lineEdit->setValidator(new QRegularExpressionValidator(
        QRegularExpression("(0[xX])?[0-9a-fA-F]{0,4}"), _serial_groupBox));

    _serial_bits_comboBox = new DsComboBox(_serial_groupBox);
    for (int i = 1; i <= 16; i++)
        _serial_bits_comboBox->addItem(QString::number(i));

    // The start, stop and clock conditions by channel, one at a time:
    // three patterns don't fit side by side.
    _serial_flag_tabs = new QTabBar(_serial_groupBox);
    for (int i = 0; i < 3; i++)
        _serial_flag_tabs->addTab(QString());
    _serial_flag_tabs->setExpanding(false);
    _serial_flag_tabs->setDrawBase(false);
    _serial_grid = new ChannelGrid(_serial_groupBox);
    connect(_serial_flag_tabs, &QTabBar::currentChanged, this, [this] { refresh_grids(); });
    _serial_grid->on_set = [this](int, int channel, QChar code) {
        const int flag = _serial_flag_tabs->currentIndex();
        PopupLineEdit *low = flag == 0 ? _serial_start_lineEdit : flag == 1 ? _serial_stop_lineEdit : _serial_edge_lineEdit;
        PopupLineEdit *high = flag == 0 ? _serial_start_ext32_lineEdit : flag == 1 ? _serial_stop_ext32_lineEdit : _serial_edge_ext32_lineEdit;
        PopupLineEdit *field = channel >= 16 ? high : low;
        if (!field)
            return;
        trigger::ChannelPattern change;
        change.insert(channel, code);
        field->setText(trigger::patch_stage_pattern(field->text(), channel >= 16 ? 16 : 0, change));
        lineEdit_highlight(field);
    };

    QGridLayout *serial_glayout = new QGridLayout();
    serial_glayout->setVerticalSpacing(5);
    int row = 0;
    // The three conditions form a table: the bit rulers head the column
    // once, each condition's fields under its name.
    if (ext32)
        serial_glayout->addWidget(make_ruler("31 --------- 24 23 --------- 16", _serial_groupBox), row++, 0, 1, 2);
    serial_glayout->addWidget(make_ruler("15 ---------- 8 7 ----------- 0", _serial_groupBox), row++, 0, 1, 2);
    auto add_flag = [&](QLabel *label, PopupLineEdit *high, PopupLineEdit *low) {
        // A little more room above a name than below it, so it reads with
        // its own fields rather than the ones above.
        if (label != _serial_start_label)
            serial_glayout->addItem(new QSpacerItem(0, 2), row++, 0);
        serial_glayout->addWidget(label, row++, 0, 1, 2);
        if (high)
            serial_glayout->addWidget(high, row++, 0, 1, 2);
        serial_glayout->addWidget(low, row++, 0, 1, 2);
    };
    add_flag(_serial_start_label, _serial_start_ext32_lineEdit, _serial_start_lineEdit);
    add_flag(_serial_stop_label, _serial_stop_ext32_lineEdit, _serial_stop_lineEdit);
    add_flag(_serial_edge_label, _serial_edge_ext32_lineEdit, _serial_edge_lineEdit);
    serial_glayout->addItem(new QSpacerItem(0, 8), row++, 0);
    serial_glayout->addWidget(_serial_flag_tabs, row++, 0, 1, 2, Qt::AlignLeft);
    serial_glayout->addWidget(_serial_grid, row++, 0, 1, 2);
    serial_glayout->addItem(new QSpacerItem(0, 10), row++, 0);

    _serial_data_label->setBuddy(_serial_data_comboBox);
    _serial_value_label->setBuddy(_serial_value_lineEdit);
    _serial_hex_label->setBuddy(_serial_hex_lineEdit);
    _data_bits_label = new QLabel(_serial_groupBox);
    _data_bits_label->setBuddy(_serial_bits_comboBox);
    // The data channel and its width on one row.
    auto data_row = new QHBoxLayout();
    data_row->addWidget(_serial_data_label);
    data_row->addWidget(_serial_data_comboBox);
    data_row->addSpacing(15);
    data_row->addWidget(_data_bits_label);
    data_row->addWidget(_serial_bits_comboBox);
    data_row->addStretch(1);
    serial_glayout->addLayout(data_row, row++, 0, 1, 2);
    serial_glayout->addWidget(_serial_value_label, row++, 0, 1, 2);
    serial_glayout->addWidget(_serial_value_lineEdit, row++, 0, 1, 2);
    auto hex_row = new QHBoxLayout();
    hex_row->setSpacing(5);
    hex_row->addWidget(_serial_hex_label);
    hex_row->addWidget(_serial_hex_lineEdit);
    hex_row->addStretch(1);
    serial_glayout->addLayout(hex_row, row++, 0, 1, 2);
    serial_glayout->setColumnStretch(1, 1);

    QVBoxLayout *serial_layout = new QVBoxLayout();
    serial_layout->addWidget(make_legend(_serial_groupBox));
    serial_layout->addSpacing(10);
    serial_layout->addLayout(serial_glayout);
    serial_layout->addStretch(1);
    _serial_groupBox->setLayout(serial_layout);

    // Tab through the page as it reads.
    QList<QWidget *> serial_order;
    if (ext32)
        serial_order << _serial_start_ext32_lineEdit << _serial_start_lineEdit
                     << _serial_stop_ext32_lineEdit << _serial_stop_lineEdit
                     << _serial_edge_ext32_lineEdit << _serial_edge_lineEdit;
    else
        serial_order << _serial_start_lineEdit << _serial_stop_lineEdit << _serial_edge_lineEdit;
    serial_order << _serial_flag_tabs;
    for (int i = 1; i < serial_order.size(); i++)
        QWidget::setTabOrder(serial_order.at(i - 1), serial_order.at(i));

    connect(_serial_value_lineEdit, &QLineEdit::editingFinished, this, [this] {
        normalize_serial_value();
        lineEdit_highlight(_serial_value_lineEdit);
    });
    connect(_serial_value_lineEdit, SIGNAL(textChanged(const QString&)),
                this, SLOT(on_serial_value_changed(const QString&)));
    connect(_serial_value_lineEdit, &QLineEdit::textChanged, this, [this] { update_summary(); });
    connect(_serial_hex_lineEdit, SIGNAL(editingFinished()),
                this, SLOT(on_serial_hex_changed()));
    // While typing too, so Start never arms a value the field doesn't show.
    connect(_serial_hex_lineEdit, &QLineEdit::textEdited, this, [this] { apply_serial_hex(false); });
    connect(_serial_data_comboBox, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] { update_summary(); });
    connect(_serial_bits_comboBox, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] {
        normalize_serial_value();
        on_serial_value_changed(_serial_value_lineEdit->text());
        update_summary();
    });

    // In AdvPage order. A rebuild (another channel count) keeps the page and
    // the stage the trigger type and stage count call for.
    _adv_pages->addWidget(_stage_box);
    _adv_pages->addWidget(_serial_groupBox);
    _adv_pages->setCurrentIndex(_serial_radioButton->isChecked() ? SerialPage : StagePage);
    update_grid_rows();
    select_stage(0);
    update_tab_order();
    guard_wheel();

    UpdateFont();
    highlight_fields();
}

void TriggerDock::guard_wheel()
{
    // A property marks them rather than a set of pointers here, which had
    // to drop a widget when it was destroyed: at exit that ran while Qt
    // deleted the children after the dock's own members were gone.
    for (QWidget *w : _widget->findChildren<QWidget *>()) {
        if ((qobject_cast<QComboBox *>(w) || qobject_cast<KeyLineEdit *>(w) || qobject_cast<QSlider *>(w)) &&
            !w->property(WheelGuardProperty).toBool()) {
            w->installEventFilter(this);
            // Clicked or tabbed to, not focused by the wheel.
            if (w->focusPolicy() == Qt::WheelFocus)
                w->setFocusPolicy(Qt::StrongFocus);
            w->setProperty(WheelGuardProperty, true);
        }
    }
}

void TriggerDock::update_tab_order()
{
    // Tab goes down the page as it reads. The widgets were created in
    // another order: the stage editor before the bus editor above it, and in
    // each stage the logic and the counter before the patterns. (The serial
    // page sets its own order.)
    QList<QWidget *> order;
    order << _stage_list;
    if (_bus_group)
        order << _bus_combo << _bus_pattern_combo << _bus_value << _bus_apply << _bus_clear;
    for (int i = 0; i < _value0_lineEdit_list.size(); i++) {
        order << _inv0_comboBox_list.at(i);
        if (auto high = ext32_field(_value0_ext32_lineEdit_list, i))
            order << high;
        order << _value0_lineEdit_list.at(i) << _logic_comboBox_list.at(i) << _inv1_comboBox_list.at(i);
        if (auto high = ext32_field(_value1_ext32_lineEdit_list, i))
            order << high;
        order << _value1_lineEdit_list.at(i) << _count_spinBox_list.at(i) << _contiguous_checkbox_list.at(i)
              << _duration_lineEdit_list.at(i);
    }
    // One stop for each grid: only its current cell takes Tab.
    if (_stage_grid)
        order << _stage_grid->cells();
    for (int i = 1; i < order.size(); i++)
        QWidget::setTabOrder(order.at(i - 1), order.at(i));
    // The serial page: its conditions' fields (setup_adv_tab()), the switch,
    // the grid, then the data settings.
    if (_serial_grid) {
        QList<QWidget *> serial;
        serial << _serial_flag_tabs << _serial_grid->cells() << _serial_data_comboBox
               << _serial_bits_comboBox << _serial_value_lineEdit << _serial_hex_lineEdit;
        for (int i = 1; i < serial.size(); i++)
            QWidget::setTabOrder(serial.at(i - 1), serial.at(i));
    }
}

void TriggerDock::lineEdit_highlight(PopupLineEdit *dst) {
    if (dst == NULL)
        return;

    // The conditions in the field's own text colour and the don't-care X's
    // dimmed (65 %, 4.5:1 on the light themes' fields), so the conditions
    // stand out. (They used to be red,
    // which here means an error, and too faint on dark fields.) The window
    // text colour: the themes' stylesheets don't put a field's text and
    // background colours into its palette.
    QColor dim = _widget->palette().color(QPalette::WindowText);
    dim.setAlphaF(0.65);
    QTextCharFormat fmt;
    fmt.setForeground(dim);
    QList<QInputMethodEvent::Attribute> attributes;
    for (int i = 0; i < dst->text().size(); i++) {
        if (dst->text().at(i).toUpper() == QLatin1Char('X'))
            attributes.append(QInputMethodEvent::Attribute(QInputMethodEvent::TextFormat, i-dst->cursorPosition(), 1, fmt));
    }
    QInputMethodEvent event(QString(), attributes);
    QCoreApplication::sendEvent(dst, &event);
}

void TriggerDock::align_rulers()
{
    // A bit ruler's text starts where a pattern field's text does: after the
    // field's frame, padding and Qt's 2px margin, which differ by style (the
    // System theme's fields start about 8px further in).
    PopupLineEdit *field = nullptr;
    for (auto w : _fixed_font_widgets) {
        if ((field = qobject_cast<PopupLineEdit *>(w)))
            break;
    }
    if (!field)
        return;
    field->ensurePolished();
    QStyleOptionFrame option;
    option.initFrom(field);
    option.rect = QRect(QPoint(0, 0), field->sizeHint());
    option.lineWidth = field->style()->pixelMetric(QStyle::PM_DefaultFrameWidth, &option, field);
    const int text_x = field->style()->subElementRect(QStyle::SE_LineEditContents, &option, field).left() +
                       field->textMargins().left() + 2;
    for (auto w : _fixed_font_widgets) {
        auto ruler = qobject_cast<QLabel *>(w);
        if (!ruler)
            continue;
        ruler->ensurePolished();
        ruler->setIndent(std::max(0, text_x - ruler->contentsRect().left() - ruler->margin()));
    }
}

void TriggerDock::highlight_fields()
{
    // Every pattern field, in the current theme's colours.
    for (auto w : _fixed_font_widgets) {
        if (auto field = qobject_cast<PopupLineEdit *>(w)) {
            field->ensurePolished();
            lineEdit_highlight(field);
        }
    }
}

void TriggerDock::try_commit_trigger()
{
    int mode = _session->get_device()->get_work_mode();
    bool bInstant = _session->is_instant();

    ds_trigger_reset();

    if (mode != LOGIC || bInstant){
        return;
    }

    if (commit_trigger() == false) 
    {
        /* simple trigger check trigger_enable */
        for(auto s : _session->get_signals()){ 
            if (s->signal_type() == SR_CHANNEL_LOGIC) {
                view::LogicSignal *logicSig = (view::LogicSignal*)s;
                logicSig->commit_trig();
            }
        }
    }
}

void TriggerDock::on_serial_value_changed(const QString &v)
{
    if (_is_serial_val_setting)
        return;
    // The hex field shows the last Data bits positions while they are all
    // levels, and "Mixed" otherwise.
    const int bits = std::max(1, _serial_bits_comboBox->currentText().toInt());
    const QString used = QString(v).remove(QLatin1Char(' ')).toUpper().right(bits);
    bool ok = !used.isEmpty() && !used.contains(QLatin1Char('X'));
    const quint64 value = ok ? used.toULongLong(&ok, 2) : 0;
    _serial_hex_lineEdit->setPlaceholderText(used.count(QLatin1Char('X')) == used.size() ?
        bus_text("IDS_DLG_BUS_DONT_CARE", "Don't care") : bus_text("IDS_DLG_BUS_CUSTOM", "Mixed"));
    // Typing in the hex field doesn't come here (apply_serial_hex), so this
    // only reformats it: after Enter, or when the value changed elsewhere.
    const QSignalBlocker blocker(_serial_hex_lineEdit);
    _serial_hex_lineEdit->setText(ok ? bus_hex(value, bits) : QString());
}

void TriggerDock::on_serial_hex_changed()
{
    apply_serial_hex(true);
}

void TriggerDock::apply_serial_hex(bool finished)
{
    if (_is_serial_val_setting)
        return;
    QString digits = _serial_hex_lineEdit->text().trimmed();
    if (digits.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive))
        digits = digits.mid(2);
    const int bits = std::max(1, _serial_bits_comboBox->currentText().toInt());
    bool ok = false;
    const quint64 value = digits.toULongLong(&ok, 16);
    // An empty field, or more bits than Data bits, leaves the value as it is
    // (and, once done, the field shows the value again).
    if (!ok || (bits < 64 && (value >> bits) != 0)) {
        if (finished)
            on_serial_value_changed(_serial_value_lineEdit->text());
        return;
    }
    // The last Data bits positions take the value, the first bit read first.
    QStringList positions;
    for (int bit = TriggerProbes - 1; bit >= 0; bit--)
        positions << (bit < bits ? QString::number((value >> bit) & 1) : QStringLiteral("X"));
    _is_serial_val_setting = true;
    _serial_value_lineEdit->setText(positions.join(QLatin1Char(' ')));
    lineEdit_highlight(_serial_value_lineEdit);
    _is_serial_val_setting = false;
    if (finished)
        on_serial_value_changed(_serial_value_lineEdit->text());
    update_summary();
}

//------------------------------------------------------------- control interface

TriggerDock::ControlStage::ControlStage() :
    or_logic(false),
    contiguous(false),
    count(1)
{
    negate[0] = negate[1] = false;
}

PopupLineEdit *TriggerDock::ext32_field(const QVector<PopupLineEdit *> &list, int i) const
{
    // The fields for channels 16-31 exist only with 32 trigger channels.
    if (_cur_ch_num != 32 || i < 0 || i >= list.size())
        return nullptr;
    return list.at(i);
}

trigger::ChannelPattern TriggerDock::read_pattern(PopupLineEdit *low, PopupLineEdit *high) const
{
    auto pattern = trigger::decode_stage_pattern(low->text(), 0);
    if (high) {
        const auto upper = trigger::decode_stage_pattern(high->text(), 16);
        for (auto it = upper.cbegin(); it != upper.cend(); ++it)
            pattern.insert(it.key(), it.value());
    }
    return conditions_only(pattern);
}

void TriggerDock::write_pattern(PopupLineEdit *low, PopupLineEdit *high,
                                const trigger::ChannelPattern &pattern)
{
    // Full width and upper case: the trigger commit reads every position, and
    // takes anything but X 1 R F C as a low level.
    low->setText(trigger::patch_stage_pattern(AllDontCare, 0, pattern));
    lineEdit_highlight(low);
    if (high) {
        high->setText(trigger::patch_stage_pattern(AllDontCare, 16, pattern));
        lineEdit_highlight(high);
    }
}

TriggerDock::ControlTrigger TriggerDock::control_trigger() const
{
    ControlTrigger t;

    if (_simple_radioButton->isChecked())
        t.mode = SIMPLE_TRIGGER;
    else
        t.mode = _serial_radioButton->isChecked() ? SERIAL_TRIGGER : ADV_TRIGGER;

    t.position = _position_slider->value();
    t.simple = conditions_only(simple_pattern());

    const int stages = stages_comboBox->currentIndex() + 1;
    for (int i = 0; i < stages && i < _value0_lineEdit_list.size(); i++) {
        ControlStage s;
        s.pattern[0] = read_pattern(_value0_lineEdit_list.at(i), ext32_field(_value0_ext32_lineEdit_list, i));
        s.pattern[1] = read_pattern(_value1_lineEdit_list.at(i), ext32_field(_value1_ext32_lineEdit_list, i));
        s.negate[0] = _inv0_comboBox_list.at(i)->currentIndex() == 1;
        s.negate[1] = _inv1_comboBox_list.at(i)->currentIndex() == 1;
        s.or_logic = _logic_comboBox_list.at(i)->currentIndex() == 0;
        s.contiguous = _contiguous_checkbox_list.at(i)->isChecked();
        // An untouched Counter field reads as 0, which the hardware takes as 1.
        s.count = std::max(1, _count_spinBox_list.at(i)->value());
        t.stages.push_back(s);
    }

    const bool ext32 = _cur_ch_num == 32;
    t.serial.start = read_pattern(_serial_start_lineEdit, ext32 ? _serial_start_ext32_lineEdit : nullptr);
    t.serial.stop = read_pattern(_serial_stop_lineEdit, ext32 ? _serial_stop_ext32_lineEdit : nullptr);
    t.serial.clock = read_pattern(_serial_edge_lineEdit, ext32 ? _serial_edge_ext32_lineEdit : nullptr);
    t.serial.channel = _serial_data_comboBox->currentIndex();
    t.serial.bits = _serial_bits_comboBox->currentText().toInt();
    t.serial.value = _serial_value_lineEdit->text().remove(QLatin1Char(' ')).toUpper();

    return t;
}

void TriggerDock::control_changed()
{
    update_bus_editor();
    update_summary();
    emit trigger_changed();
}

void TriggerDock::set_control_position(int position)
{
    _position_slider->setValue(position);
}

void TriggerDock::set_control_simple(const trigger::ChannelPattern &conditions)
{
    {
        const QScopedValueRollback<bool> applying(_applying_bus, true);
        for (auto signal : _session->get_signals()) {
            auto logic = qobject_cast<view::LogicSignal *>(signal);
            if (!logic)
                continue;
            int trig = view::LogicSignal::NONTRIG;
            switch (conditions.value(logic->get_index(), QLatin1Char('X')).toLatin1()) {
                case 'R': trig = view::LogicSignal::POSTRIG; break;
                case '1': trig = view::LogicSignal::HIGTRIG; break;
                case 'F': trig = view::LogicSignal::NEGTRIG; break;
                case '0': trig = view::LogicSignal::LOWTRIG; break;
                case 'C': trig = view::LogicSignal::EDGTRIG; break;
            }
            logic->set_trig(trig);
        }
    }
    control_changed();
}

void TriggerDock::set_control_stages(const QVector<ControlStage> &stages)
{
    {
        const QScopedValueRollback<bool> applying(_applying_bus, true);
        // Stages past the active ones go back to their defaults.
        for (int i = 0; i < TriggerStages && i < _value0_lineEdit_list.size(); i++) {
            const ControlStage s = i < stages.size() ? stages.at(i) : ControlStage();
            write_pattern(_value0_lineEdit_list.at(i), ext32_field(_value0_ext32_lineEdit_list, i), s.pattern[0]);
            write_pattern(_value1_lineEdit_list.at(i), ext32_field(_value1_ext32_lineEdit_list, i), s.pattern[1]);
            _inv0_comboBox_list.at(i)->setCurrentIndex(s.negate[0] ? 1 : 0);
            _inv1_comboBox_list.at(i)->setCurrentIndex(s.negate[1] ? 1 : 0);
            _logic_comboBox_list.at(i)->setCurrentIndex(s.or_logic ? 0 : 1);
            _contiguous_checkbox_list.at(i)->setChecked(s.contiguous);
            _count_spinBox_list.at(i)->setValue(s.count);
        }
        const int count = std::max(1, std::min((int)stages.size(), (int)TriggerStages));
        stages_comboBox->setCurrentIndex(count - 1);
    }
    control_changed();
}

void TriggerDock::set_control_mode(int mode)
{
    {
        const QScopedValueRollback<bool> applying(_applying_bus, true);
        // The caller has checked advanced_available().
        if (mode == SIMPLE_TRIGGER) {
            _simple_radioButton->setChecked(true);
            simple_trigger();
        }
        else {
            const bool serial = mode == SERIAL_TRIGGER;
            (serial ? _serial_radioButton : _adv_radioButton)->setChecked(true);
            _adv_pages->setCurrentIndex(serial ? SerialPage : StagePage);
            widget_enable(0);
            update_trigger_mode();
        }
    }
    control_changed();
}

int TriggerDock::max_position() const
{
    return _position_slider->maximum();
}

bool TriggerDock::advanced_available(QString &reason) const
{
    // As adv_trigger() decides.
    if (!_session->get_device()->is_hardware_logic()) {
        reason = "The advanced and serial triggers need DSLogic hardware.";
        return false;
    }
    bool stream = false;
    _session->get_device()->get_config_bool(SR_CONF_STREAM, stream);
    if (stream) {
        reason = "Stream mode doesn't support the advanced and serial triggers.";
        return false;
    }
    return true;
}

QSet<int> TriggerDock::trigger_channels() const
{
    QSet<int> channels;
    for (auto signal : _session->get_signals()) {
        auto logic = qobject_cast<view::LogicSignal *>(signal);
        // Stacking leaves the secondary's channels out of the trigger.
        if (logic && logic->enabled() && logic->trigger_options_enabled() &&
            logic->get_index() >= 0 && logic->get_index() < _cur_ch_num)
            channels.insert(logic->get_index());
    }
    return channels;
}

void TriggerDock::UpdateLanguage()
{
    retranslateUi();
}

void TriggerDock::UpdateTheme()
{
    reStyle();
}

void TriggerDock::UpdateFont()
{
    // The contents at the Font size, the dock's title one point larger, as
    // in the other docks (the whole dock used to be one point larger).
    QFont font = this->font();
    font.setPointSizeF(AppConfig::Instance().appOptions.fontSize);
    QFont title = font;
    title.setPointSizeF(font.pointSizeF() + 1);
    this->parentWidget()->setFont(title);
    this->setFont(font);
    _adv_pages->setFont(font);

    // The patterns and their bit rulers share one fixed-width font, so the
    // rulers' numbers stand over their bits. The family is set
    // outright: a copy of the system font claims none of its attributes, and
    // the pages' font set just above would replace it.
    QFont fixed = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    if (!QFontInfo(fixed).fixedPitch()) {
        // Without a desktop platform theme Qt's "fixed" font is the default
        // one, which isn't; ask for any monospaced face instead.
        fixed = QFont(QStringLiteral("monospace"));
        fixed.setStyleHint(QFont::TypeWriter);
    }
    fixed.setFamily(QFontInfo(fixed).family());
    fixed.setFixedPitch(true);
    fixed.setPointSizeF(AppConfig::Instance().appOptions.fontSize);
    for (auto w : _fixed_font_widgets)
        w->setFont(fixed);

    auto edits = this->findChildren<PopupLineEdit*>();
    int lineH = 30;

    for(auto o : edits)
    { 
        if (o != _serial_hex_lineEdit && o->text() != "")
        { 
            QRect rc = o->fontMetrics().boundingRect(o->text());
            QSize size(rc.width() + 20, rc.height() + 6); 
            o->setMinimumSize(size);
            lineH = size.height();
        }       
    }

    _serial_hex_lineEdit->setFixedHeight(lineH);
    align_rulers();
    // Room for a 16-bit value with its 0x.
    _serial_hex_lineEdit->setFixedWidth(_serial_hex_lineEdit->fontMetrics().horizontalAdvance(QStringLiteral("0xFFFF")) + 20);
    // The counter and its duration as wide as ten digits (a 32-bit count),
    // not Qt's default of about 17 characters: with "at 250 MHz" beside the
    // duration that set the dock's width in Chinese. The frame and padding
    // as in update_bus_metrics().
    for (auto list : {&_count_spinBox_list, &_duration_lineEdit_list}) {
        for (auto field : *list) {
            const QFontMetrics field_fm(field->font());
            const int frame = field->minimumSizeHint().width() - field_fm.maxWidth();
            field->setFixedWidth(frame + field_fm.horizontalAdvance(QStringLiteral("0000000000")) + 4);
        }
    }

    // The serial page takes the height its one-column layout needs (it used
    // to be a fixed estimate).
    update_bus_metrics();
    update_min_width();
}

} // namespace dock
} // namespace pv
