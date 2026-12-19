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

namespace pv {
namespace dock {

namespace {
QString bus_text(const char *key, const char *fallback)
{
    return QString::fromUtf8(L_S(STR_PAGE_DLG, key, fallback));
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

// The stages. With its tab bar hidden (a single stage) the stage editor
// fills the tab widget, but QTabWidget still asks for 10px more height than
// it gives it, which showed as empty room under the last row. The widths
// stay QTabWidget's, so the dock keeps its width whatever the stage count.
class StageTabs : public QTabWidget
{
public:
    explicit StageTabs(QWidget *parent) : QTabWidget(parent) {}
    QSize sizeHint() const override { return fit(QTabWidget::sizeHint(), &QWidget::sizeHint); }
    QSize minimumSizeHint() const override
    {
        return fit(QTabWidget::minimumSizeHint(), &QWidget::minimumSizeHint);
    }
    int heightForWidth(int width) const override
    {
        const int page = bare() ? currentWidget()->heightForWidth(width) : -1;
        return page >= 0 ? page : QTabWidget::heightForWidth(width);
    }

private:
    bool bare() const { return tabBar()->isHidden() && currentWidget(); }
    QSize fit(QSize size, QSize (QWidget::*hint)() const) const
    {
        if (bare())
            size.setHeight((currentWidget()->*hint)().height());
        return size;
    }
};
}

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
    // The themes leave no gap between a check box and its text (radio
    // buttons get 5px); these two carry their own text.
    const QString CheckBoxGap = QStringLiteral("QCheckBox { spacing: 5px; }");
}

TriggerDock::TriggerDock(QWidget *parent, SigSession *session) :
    QScrollArea(parent),
    _session(session)
{
    _bus_group = nullptr;
    _bus_hint = nullptr;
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
    _serial_hex_checkbox = NULL;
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
    _position_label->setBuddy(_position_spinBox);

    _stages_label = new QLabel(_widget);
    _stages_label->setDisabled(true);
    stages_comboBox = new DsComboBox(_widget);

    for (int i = 1; i <= TriggerStages; i++){
        stages_comboBox->addItem(QString::number(i));
    }

    stages_comboBox->setDisabled(true);
    _stages_label->setBuddy(stages_comboBox);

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
    QGridLayout *gLayout = new QGridLayout();
    gLayout->setVerticalSpacing(5);
    gLayout->addWidget(_summary_row, 0, 0, 1, 3);
    gLayout->addWidget(_position_label, 1, 0);
    gLayout->addWidget(_position_spinBox, 1, 1);
    //tr
    gLayout->addWidget(new QLabel("%", _widget), 1, 2);
    gLayout->addWidget(_position_slider, 2, 0, 1, 3);
    gLayout->addWidget(_stages_label, 3, 0);
    gLayout->addWidget(stages_comboBox, 3, 1);
    gLayout->setColumnStretch(2, 1);

    layout->addLayout(modes_layout);
    layout->addSpacing(8);
    layout->addLayout(gLayout);
    layout->addWidget(_bus_group);
    layout->addWidget(_bus_hint);
    layout->addWidget(_adv_pages);
    layout->addStretch(1);
    _widget->setLayout(layout);

    this->setWidget(_widget);
    _widget->setObjectName("triggerWidget");

    ADD_UI(this);
    update_mode_availability();
    update_mode_sections();
    update_view();
}

TriggerDock::~TriggerDock()
{
    REMOVE_UI(this);
}

void TriggerDock::retranslateUi()
{
    if (_bus_group) {
        _bus_group->setTitle(bus_text("IDS_DLG_BUS_TITLE", "Parallel bus"));
        _bus_apply->setText(bus_text("IDS_DLG_BUS_APPLY", "Apply"));
        _bus_clear->setText(bus_text("IDS_DLG_BUS_CLEAR", "Clear"));
        _bus_clear->setToolTip(bus_text("IDS_DLG_BUS_CLEAR_HELP", "Set this bus's data channels to don't care in the selected trigger pattern."));
        _bus_value->setToolTip(bus_text("IDS_DLG_BUS_VALUE_HELP", "Hex value (optional 0x prefix). Applying replaces data-channel triggers only."));
        _bus_value->setAccessibleName(bus_text("IDS_DLG_BUS_VALUE", "Bus hex value"));
        _bus_pattern_combo->setItemText(0, bus_text("IDS_DLG_BUS_PATTERN0", "Pattern 0"));
        _bus_pattern_combo->setItemText(1, bus_text("IDS_DLG_BUS_PATTERN1", "Pattern 1"));
        _bus_hint->setText(bus_text("IDS_DLG_BUS_CONFIGURE", "Configure a Parallel decoder to enter a bus trigger value."));
        update_view();
    }
    _simple_radioButton->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SIMPLE_TRIGGER), "Simple Trigger"));
    _adv_radioButton->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ADVANCED_TRIGGER), "Advanced Trigger"));
    _serial_radioButton->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SERIAL_TRIGGER), "Serial Trigger"));
    _position_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIGGER_POSITION), "Trigger Position: "));
    _stages_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TOTAL_TRIGGER_STAGES), "Total Trigger Stages: "));
    _serial_start_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_START_FLAG), "Start Flag: "));
    _serial_stop_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_STOP_FLAG), "Stop Flag: "));
    _serial_edge_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_CLOCK_FLAG), "Clock Flag: "));
    _serial_data_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_DATA_CHANNEL), "Data Channel: "));
    _serial_value_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_DATA_VALUE), "Data Value: "));
    _serial_hex_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SERIAL_HEX), "Hex:"));
    _serial_hex_checkbox->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SERIAL_INPUT_AS_HEX), "Input in hex format"));

    const QString legend = legend_lines().join(QLatin1Char('\n'));
    update_legends();
    for (auto field : {_serial_start_lineEdit, _serial_stop_lineEdit, _serial_edge_lineEdit, _serial_value_lineEdit})
        field->setToolTip(legend);
    if (_cur_ch_num == 32) {
        for (auto field : {_serial_start_ext32_lineEdit, _serial_stop_ext32_lineEdit, _serial_edge_ext32_lineEdit})
            field->setToolTip(legend);
    }
    _data_bits_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_DATA_BITS), "Data Bits: "));

    const QString match_help = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MATCH_HELP),
        "==: the pattern matches when the channels show it. !=: when they don't.");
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
        label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_COUNTER_LABEL), "Counter: "));

    for (auto box : _contiguous_checkbox_list)
        box->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_CONTIGUOUS), "Contiguous"));

    _clear_all_button->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_CLEAR_ALL), "Clear all"));
    _clear_all_button->setToolTip(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_CLEAR_ALL_HELP),
        "Remove every channel's trigger condition."));
    update_summary();
    for (auto label : _pattern0_label_list)
        label->setText(bus_text("IDS_DLG_BUS_PATTERN0", "Pattern 0"));
    for (auto label : _pattern1_label_list)
        label->setText(bus_text("IDS_DLG_BUS_PATTERN1", "Pattern 1"));
    update_accessible_names();
    update_mode_availability();
    update_min_width();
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

void TriggerDock::update_accessible_names()
{
    const QString in_stage = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ACC_STAGE), "Stage %1: %2");
    const QString stage_tab = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ACC_STAGE_TAB), "Stage %1");
    const QString channels = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ACC_CHANNELS), "%1, channels %2 to %3");
    const QString match = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ACC_MATCH), "%1, comparison");
    const QString logic = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ACC_LOGIC), "How the patterns combine");
    const QString counter = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_COUNTER), "Counter");
    const QString contiguous = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_CONTIGUOUS), "Contiguous");
    const QString pattern[2] = {bus_text("IDS_DLG_BUS_PATTERN0", "Pattern 0"),
                                bus_text("IDS_DLG_BUS_PATTERN1", "Pattern 1")};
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
#if QT_CONFIG(accessibility)
        if (i < _stage_tabWidget->count())
            _stage_tabWidget->tabBar()->setAccessibleTabName(i, stage_tab.arg(stage));
#endif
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
    update_stage_tabs_style();
    update_min_width();
}

void TriggerDock::update_stage_tabs_style()
{
    // The themes pad a tab pane on the right, so the stage editor's frame
    // ended short of the bus group's right above it, and shift it up 1px
    // under its tab bar, which without the bar put the frame's top edge out
    // of view. The System theme draws a frame of its own around the pane.
    QString style;
    if (!AppConfig::Instance().IsSystemStyle()) {
        style = QStringLiteral("QTabWidget::pane { padding-right: 0px; }");
        if (_stage_tabWidget->count() < 2)
            style += QStringLiteral(" QTabWidget::pane:top { top: 0px; }");
    }
    if (_stage_tabWidget->styleSheet() != style)
        _stage_tabWidget->setStyleSheet(style);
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
    stages_comboBox->setVisible(stages);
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
    for (QWidget *page : {_stage_tabWidget->currentWidget(), static_cast<QWidget *>(_serial_groupBox)}) {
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
}

void TriggerDock::update_bus_metrics()
{
    if (!_bus_group)
        return;
    const QFontMetrics fm(_bus_group->font());
    // The title sits on the frame; keep the first row clear of it.
    _bus_group->layout()->setContentsMargins(9, fm.height() + 4, 9, 9);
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
    // A bus value's summary, the usual long one: levels on the first three
    // channels (the summary lists the lowest), and the rest.
    const QStringList lines = legend_lines();
    QString level;
    for (int line : {1, 2}) {
        QString code, meaning;
        if (line < lines.size())
            split_legend_line(lines.at(line), code, meaning);
        if (meaning.size() > level.size())
            level = meaning;
    }
    QVector<view::LogicSignal *> logic;
    for (auto signal : _session->get_signals()) {
        if (auto l = qobject_cast<view::LogicSignal *>(signal))
            logic.push_back(l);
    }
    std::sort(logic.begin(), logic.end(), [](view::LogicSignal *a, view::LogicSignal *b) {
        return a->get_index() < b->get_index();
    });
    QStringList items;
    for (int i = 0; i < 3; i++) {
        const QString name = i < logic.size() ? logic.at(i)->get_name() : QString::number(i);
        items.push_back(QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_ITEM), "%1: %2")).arg(name, level));
    }
    const QString list = QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_MORE), "%1 and %2 more"))
        .arg(items.join(QStringLiteral(", "))).arg(std::max(13, (int)logic.size() - 3));
    return QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_SUMMARY), "Triggers on %1.")).arg(list);
}

void TriggerDock::update_text_reserves()
{
    // The bus status and the trigger summary keep the lines their longer
    // texts take at the dock's width, so a message appearing, or conditions
    // being added, doesn't push the editors below down. (The warning about
    // the secondary analyzers' channels, which only stacking shows, lists
    // bits and may take more.)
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

    using trigger::BusValueError;
    QStringList messages;
    for (auto error : {BusValueError::EmptyBus, BusValueError::InvalidHex, BusValueError::OutOfRange,
                       BusValueError::UnmappedBit, BusValueError::UnavailableChannel,
                       BusValueError::ConflictingBits, BusValueError::NoTriggerChannel})
        messages.push_back(bus_value_error(error));
    messages << bus_text("IDS_DLG_BUS_ACQUIRING", "Bus trigger editing is unavailable during acquisition.")
             << bus_text("IDS_DLG_BUS_TARGET", "Bus values apply to simple triggers and active stage patterns.")
             << bus_text("IDS_DLG_BUS_CUSTOM_HELP", "Current bits contain edges or don't-care values. Enter hex to replace them with levels.")
             << bus_text("IDS_DLG_BUS_EDGES", "Replaces %1 edge conditions on data channels with levels.").arg(16)
             << bus_text("IDS_DLG_BUS_EDGES_ONE", "Replaces 1 edge condition on a data channel with a level.")
             << bus_text("IDS_DLG_BUS_CHANGED", "The bus mapping changed. Check the decoder channels and try again.");
    // On the rows: a minimum height on a wrapped label itself would make it
    // ask for the width that fits its text into that height.
    auto bus_layout = qobject_cast<QGridLayout *>(_bus_group->layout());
    const QMargins group_margins = bus_layout->contentsMargins();
    const int status_width = width_of(_bus_status, content - group_margins.left() - group_margins.right());
    bus_layout->setRowMinimumHeight(BusStatusRow, reserve_for(_bus_status, status_width, messages));

    const int summary_width = width_of(_summary_label,
        content - _clear_all_button->sizeHint().width() - _summary_row->layout()->spacing());
    _summary_row->setMinimumHeight(reserve_for(_summary_label, summary_width, {summary_sample()}));
}

bool TriggerDock::eventFilter(QObject *watched, QEvent *event)
{
    // A new width for the summary or the status may change their lines. On
    // the first show their resize comes before they count as visible.
    if ((event->type() == QEvent::Resize || event->type() == QEvent::Show) &&
        (watched == _summary_label || watched == _bus_status))
        update_text_reserves();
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
    // The inactive stages' tabs are taken out rather than hidden: the bar
    // then hides itself for a single stage, where a lone "1" tab had nothing
    // to switch to, and takes no room while hidden. Stage i stays tab i.
    const int stages = std::max(1, std::min(stages_comboBox->currentText().toInt(),
                                            (int)_stage_groupBox_list.size()));
    if (_stage_tabWidget->count() == stages) {
        update_stage_tabs_style();
        return;
    }
    const int current = _stage_tabWidget->currentIndex();
    {
        const QSignalBlocker blocker(_stage_tabWidget);
        while (_stage_tabWidget->count() > stages)
            _stage_tabWidget->removeTab(_stage_tabWidget->count() - 1);
        while (_stage_tabWidget->count() < stages) {
            const int i = _stage_tabWidget->count();
            // Stages count from 1, as the stage count does.
            _stage_tabWidget->addTab(_stage_groupBox_list.at(i), QString::number(i + 1));
        }
        // A lowered stage count takes the stage being edited with it.
        _stage_tabWidget->setCurrentIndex(std::max(0, std::min(current, stages - 1)));
    }
    update_stage_tabs_style();
    update_accessible_names();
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

            if (_session->get_device()->is_virtual() || stream) {
                _simple_radioButton->setChecked(true);
                simple_trigger();
            }
        }
    }

    ret = _session->get_device()->get_config_int16(SR_CONF_TOTAL_CH_NUM, ch_num);
    if (ret) { 
        if (ch_num != _cur_ch_num) {
            _cur_ch_num = ch_num;
            setup_adv_tab();
            retranslateUi();
        }
    }

    update_mode_availability();
    this->setEnabled(_session->is_loop_mode() == false);
    update_view();
}

bool TriggerDock::commit_trigger()
{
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
            const int data_channel = _serial_data_comboBox->currentText().toInt();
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

void TriggerDock::update_view()
{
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
        if (logic)
            connect(logic, SIGNAL(trigger_changed()), this, SLOT(on_simple_trigger_changed()), Qt::UniqueConnection);
    }
    update_summary();
    update_bus_editor();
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
    _bus_pattern_combo->addItems({bus_text("IDS_DLG_BUS_PATTERN0", "Pattern 0"), bus_text("IDS_DLG_BUS_PATTERN1", "Pattern 1")});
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
    const int stage = _stage_tabWidget->currentIndex();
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
    return bus_text("IDS_DLG_BUS_PARTIAL",
        "Only the master analyzer can trigger, so the trigger ignores %1 and fires regardless of their levels. "
        "The hex value shows 0 for ignored bits.").arg(trigger::bus_bit_names(skipped));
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

void TriggerDock::update_bus_editor()
{
    if (!_bus_group || _applying_bus)
        return;

    const bool simple = _simple_radioButton->isChecked();
    const int stage = _stage_tabWidget->currentIndex();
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
    _bus_value->setPlaceholderText(bus_text("IDS_DLG_BUS_CUSTOM", "Custom"));
    const int selected = _bus_combo->currentIndex();
    if (selected >= 0 && selected < _buses.size()) {
        const auto &mapping = _buses.at(selected).mapping;
        quint32 value;
        if (trigger::read_bus_value(mapping, bus_target_pattern(), untriggerable_bus_channels(), value))
            _bus_value->setText(QStringLiteral("0x") + QString::number(value, 16)
                .toUpper().rightJustified((mapping.size() + 3) / 4, QLatin1Char('0')));
    }
    update_bus_status();
}

void TriggerDock::set_bus_status(const QString &message, const QString &warning)
{
    // The warning goes first so it stays in place while the message changes.
    const QString text = warning.isEmpty() || message.isEmpty() ?
        warning + message : warning + QLatin1Char('\n') + message;
    _bus_status->setText(text);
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
        set_bus_status(bus_value_error(mapping_error));
        return;
    }
    const QString warning = bus_partial_warning(mapping, untriggerable);
    // Clearing depends only on the mapping, never on the text in the value field.
    _bus_clear->setEnabled(true);
    const auto current = bus_target_pattern();
    bool all_dont_care = true;
    for (auto it = assignments.cbegin(); it != assignments.cend(); ++it)
        all_dont_care &= current.value(it.key()) == QLatin1Char('X');
    _bus_value->setPlaceholderText(all_dont_care ?
        bus_text("IDS_DLG_BUS_DONT_CARE", "Don't care") : bus_text("IDS_DLG_BUS_CUSTOM", "Custom"));
    const auto error = trigger::compile_bus_value(mapping,
        _bus_value->text(), available, untriggerable, assignments);
    if (error != trigger::BusValueError::None) {
        if (_bus_value->text().isEmpty())
            set_bus_status(all_dont_care ? QString() :
                bus_text("IDS_DLG_BUS_CUSTOM_HELP", "Current bits contain edges or don't-care values. Enter hex to replace them with levels."),
                warning);
        else
            set_bus_status(bus_value_error(error), warning);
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
    set_bus_status(edges, warning);
    // Only when the value would change the trigger: after Apply, or when the
    // value read back is the one entered, there is nothing to apply.
    bool changes = false;
    for (auto it = assignments.cbegin(); it != assignments.cend(); ++it)
        changes |= current.value(it.key(), QLatin1Char('X')) != it.value();
    _bus_apply->setEnabled(changes);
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
        set_bus_status(bus_text("IDS_DLG_BUS_CHANGED", "The bus mapping changed. Check the decoder channels and try again."));
        return;
    }
    trigger::ChannelPattern assignments;
    const auto untriggerable = untriggerable_bus_channels();
    const auto error = trigger::compile_bus_value(bus.mapping, clear ? QStringLiteral("0") : _bus_value->text(),
        available_bus_channels(), untriggerable, assignments);
    if (error != trigger::BusValueError::None) {
        set_bus_status(bus_value_error(error), error == trigger::BusValueError::NoTriggerChannel ?
            QString() : bus_partial_warning(bus.mapping, untriggerable));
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
            const int stage = _stage_tabWidget->currentIndex();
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
    emit trigger_changed();
}

void TriggerDock::on_simple_trigger_changed()
{
    update_summary();
    if (_applying_bus)
        return;
    update_bus_editor();
}

void TriggerDock::clear_all_triggers()
{
    if (_session->is_working())
        return;
    {
        const QScopedValueRollback<bool> applying(_applying_bus, true);
        for (auto signal : _session->get_signals()) {
            auto logic = qobject_cast<view::LogicSignal *>(signal);
            if (logic)
                logic->set_trig(view::LogicSignal::NONTRIG);
        }
    }
    update_bus_editor();
    update_summary();
    emit trigger_changed();
}

QStringList TriggerDock::legend_lines() const
{
    // One translated string, so the legend, the field tooltips, the header
    // glyph tooltips and the summary all name the codes the same way.
    return QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SERIAL_NOTE_LABEL),
        "X: Don't care\n0: Low level\n1: High level\nR: Rising edge\nF: Falling edge\nC: Rising/Falling edge"))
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
    const int count = legend_lines().size();
    const int rows = (count + 1) / 2;
    for (int i = 0; i < count; i++) {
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
        const int column = i < rows ? 0 : 2;
        // The gap between the two columns.
        if (column > 0)
            code->setContentsMargins(10, 0, 0, 0);
        grid->addWidget(code, i % rows, column, Qt::AlignLeft | Qt::AlignTop);
        grid->addWidget(meaning, i % rows, column + 1, Qt::AlignTop);
        _legend_entries.push_back({code, meaning, i});
    }
    // Spare width goes to the edges' meanings, the long ones.
    grid->setColumnStretch(3, 1);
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

void TriggerDock::update_summary()
{
    if (!_summary_row)
        return;
    const bool simple = _simple_radioButton->isChecked();
    _summary_row->setVisible(simple);
    if (!simple)
        return;

    // The condition names come from the legend, after its "X: " codes.
    QStringList names;
    for (const QString &line : legend_lines()) {
        QString code, meaning;
        split_legend_line(line, code, meaning);
        names.push_back(meaning);
    }
    auto name_of = [&](int trig) -> QString {
        const int line = trig == view::LogicSignal::POSTRIG ? 3 :
                         trig == view::LogicSignal::HIGTRIG ? 2 :
                         trig == view::LogicSignal::NEGTRIG ? 4 :
                         trig == view::LogicSignal::LOWTRIG ? 1 : 5;
        return line < names.size() ? names.at(line) : QString();
    };

    QVector<view::LogicSignal *> set;
    for (auto signal : _session->get_signals()) {
        auto logic = qobject_cast<view::LogicSignal *>(signal);
        if (logic && logic->get_trig() != view::LogicSignal::NONTRIG)
            set.push_back(logic);
    }
    std::sort(set.begin(), set.end(), [](view::LogicSignal *a, view::LogicSignal *b) {
        return a->get_index() < b->get_index();
    });

    if (set.isEmpty()) {
        _summary_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_NONE),
            "No trigger: the capture starts at once."));
    } else {
        const int shown = set.size() > 4 ? 3 : set.size();
        QStringList items;
        for (int i = 0; i < shown; i++) {
            items.push_back(QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_ITEM), "%1: %2"))
                .arg(set.at(i)->get_name(), name_of(set.at(i)->get_trig())));
        }
        QString list = items.join(QStringLiteral(", "));
        if (shown < set.size())
            list = QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_MORE), "%1 and %2 more"))
                .arg(list).arg(set.size() - shown);
        _summary_label->setText(QString(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIG_SUMMARY), "Triggers on %1.")).arg(list));
    }
    _clear_all_button->setEnabled(!set.isEmpty() && !_session->is_working());
}

QJsonObject TriggerDock::get_session()
{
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
        _count_spinBox_list.at(i)->setValue(ses[count_str].toDouble());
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
    int row;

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
    _legend_entries.clear();
    _stage_groupBox_list.clear();
    _pattern0_label_list.clear();
    _pattern1_label_list.clear();

    _value0_ext32_lineEdit_list.clear();
    _value1_ext32_lineEdit_list.clear();
    _fixed_font_widgets.clear();

    QFont font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    font.setPointSizeF(AppConfig::Instance().appOptions.fontSize);

    _stage_tabWidget = new StageTabs(_widget);
    // On top, showing only the active stages (update_stage_tabs()): a tab bar
    // down the right side was clipped by the dock and widened it.
    _stage_tabWidget->setTabPosition(QTabWidget::North);
    _stage_tabWidget->setUsesScrollButtons(true);
    _stage_tabWidget->setTabBarAutoHide(true);
    connect(_stage_tabWidget, SIGNAL(currentChanged(int)), this, SLOT(update_bus_editor()));

    const QString mask = "N N N N N N N N N N N N N N N N";
    QRegularExpression value_rx("[10XRFCxrfc ]+");
    QValidator *value_validator = new QRegularExpressionValidator(value_rx, _stage_tabWidget);

    for (int i = 0; i < TriggerStages; i++) {
        DsComboBox *_logic_comboBox = new DsComboBox(_stage_tabWidget);
        _logic_comboBox->addItem(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_OR), "Or"));
        _logic_comboBox->addItem(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_AND), "And"));
        _logic_comboBox->setCurrentIndex(1);
        _logic_comboBox_list.push_back(_logic_comboBox);

        PopupLineEdit *_value0_lineEdit = new PopupLineEdit("X X X X X X X X X X X X X X X X", _stage_tabWidget);
        _value0_lineEdit->setFont(font);
        _fixed_font_widgets.push_back(_value0_lineEdit);
        _value0_lineEdit->setValidator(value_validator);
        _value0_lineEdit->setMaxLength(TriggerProbes * 2 - 1);
        _value0_lineEdit->setInputMask(mask);
        _value0_lineEdit->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
        _value0_lineEdit_list.push_back(_value0_lineEdit);
        PopupLineEdit *_count_spinBox = new PopupLineEdit(_stage_tabWidget);
        _count_spinBox->set_number_mode(true);
        _count_spinBox->setRange(1, INT32_MAX);
        //_count_spinBox->setButtonSymbols(QAbstractSpinBox::NoButtons);
        _count_spinBox_list.push_back(_count_spinBox);
        DsComboBox *_inv0_comboBox = new DsComboBox(_stage_tabWidget);
        //tr
        _inv0_comboBox->addItem("==");
        _inv0_comboBox->addItem("!=");
        _inv0_comboBox_list.push_back(_inv0_comboBox);

        PopupLineEdit *_value1_lineEdit = new PopupLineEdit("X X X X X X X X X X X X X X X X", _stage_tabWidget);
        _value1_lineEdit->setFont(font);
        _fixed_font_widgets.push_back(_value1_lineEdit);
        _value1_lineEdit->setValidator(value_validator);
        _value1_lineEdit->setMaxLength(TriggerProbes * 2 - 1);
        _value1_lineEdit->setInputMask(mask);
        _value1_lineEdit->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
        _value1_lineEdit_list.push_back(_value1_lineEdit);
        DsComboBox *_inv1_comboBox = new DsComboBox(_stage_tabWidget);
        //tr
        _inv1_comboBox->addItem("==");
        _inv1_comboBox->addItem("!=");
        _inv1_comboBox_list.push_back(_inv1_comboBox);

        connect(_value0_lineEdit, SIGNAL(editingFinished()), this, SLOT(value_changed()));
        connect(_value1_lineEdit, SIGNAL(editingFinished()), this, SLOT(value_changed()));
        connect(_value0_lineEdit, SIGNAL(textChanged(QString)), this, SLOT(update_bus_editor()));
        connect(_value1_lineEdit, SIGNAL(textChanged(QString)), this, SLOT(update_bus_editor()));
        connect(_inv0_comboBox, SIGNAL(currentIndexChanged(int)), this, SLOT(update_bus_editor()));
        connect(_inv1_comboBox, SIGNAL(currentIndexChanged(int)), this, SLOT(update_bus_editor()));
        connect(_logic_comboBox, SIGNAL(currentIndexChanged(int)), this, SLOT(update_bus_editor()));

        QCheckBox *_contiguous_checkbox = new QCheckBox(_stage_tabWidget);
        _contiguous_checkbox->setStyleSheet(CheckBoxGap);
        _contiguous_checkbox_list.push_back(_contiguous_checkbox);

        QLabel *value0_exp_label = new QLabel("15 ---------- 8 7 ----------- 0", _stage_tabWidget);
        value0_exp_label->setFont(font);
        _fixed_font_widgets.push_back(value0_exp_label);
        QLabel *value1_exp_label = new QLabel("15 ---------- 8 7 ----------- 0", _stage_tabWidget);
        value1_exp_label->setFont(font);
        _fixed_font_widgets.push_back(value1_exp_label);

        QLabel *count_exp_label = new QLabel(_stage_tabWidget);
        _count_exp_label_list.push_back(count_exp_label);

        QVBoxLayout *stage_layout = new QVBoxLayout();
        QGridLayout *stage_glayout = new QGridLayout();
        stage_glayout->setVerticalSpacing(5);

        // Regular weight, like the serial page's flag names: the space above
        // each pattern sets it apart.
        auto pattern0_label = new QLabel(bus_text("IDS_DLG_BUS_PATTERN0", "Pattern 0"), _stage_tabWidget);
        auto pattern1_label = new QLabel(bus_text("IDS_DLG_BUS_PATTERN1", "Pattern 1"), _stage_tabWidget);
        _pattern0_label_list.push_back(pattern0_label);
        _pattern1_label_list.push_back(pattern1_label);

        // One column: each pattern's bit ruler, field and operators stacked,
        // so the page is as wide as a pattern field and no wider.
        auto add_ops = [&](DsComboBox *inv, DsComboBox *logic) {
            auto ops = new QHBoxLayout();
            // The themes' layout spacing left the two boxes touching.
            ops->setSpacing(5);
            ops->addWidget(inv);
            if (logic)
                ops->addWidget(logic);
            ops->addStretch(1);
            stage_glayout->addLayout(ops, row++, 0);
        };

        row = 0;
        stage_glayout->addWidget(pattern0_label, row++, 0);
        if (_cur_ch_num == 32) {
            PopupLineEdit *_value0_ext32_lineEdit = new PopupLineEdit("X X X X X X X X X X X X X X X X", _stage_tabWidget);
            _value0_ext32_lineEdit->setFont(font);
            _fixed_font_widgets.push_back(_value0_ext32_lineEdit);
            _value0_ext32_lineEdit->setValidator(value_validator);
            _value0_ext32_lineEdit->setMaxLength(TriggerProbes * 2 - 1);
            _value0_ext32_lineEdit->setInputMask(mask);
            _value0_ext32_lineEdit->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
            _value0_ext32_lineEdit_list.push_back(_value0_ext32_lineEdit);

            PopupLineEdit *_value1_ext32_lineEdit = new PopupLineEdit("X X X X X X X X X X X X X X X X", _stage_tabWidget);
            _value1_ext32_lineEdit->setFont(font);
            _fixed_font_widgets.push_back(_value1_ext32_lineEdit);
            _value1_ext32_lineEdit->setValidator(value_validator);
            _value1_ext32_lineEdit->setMaxLength(TriggerProbes * 2 - 1);
            _value1_ext32_lineEdit->setInputMask(mask);
            _value1_ext32_lineEdit->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
            _value1_ext32_lineEdit_list.push_back(_value1_ext32_lineEdit);
            connect(_value0_ext32_lineEdit, SIGNAL(textChanged(QString)), this, SLOT(update_bus_editor()));
            connect(_value1_ext32_lineEdit, SIGNAL(textChanged(QString)), this, SLOT(update_bus_editor()));

            QLabel *value0_ext32_exp_label = new QLabel("31 --------- 24 23 --------- 16", _stage_tabWidget);
            value0_ext32_exp_label->setFont(font);
            _fixed_font_widgets.push_back(value0_ext32_exp_label);
            QLabel *value1_ext32_exp_label = new QLabel("31 --------- 24 23 --------- 16", _stage_tabWidget);
            value1_ext32_exp_label->setFont(font);
            _fixed_font_widgets.push_back(value1_ext32_exp_label);

            stage_glayout->addWidget(value0_ext32_exp_label, row++, 0);
            stage_glayout->addWidget(_value0_ext32_lineEdit, row++, 0);
            stage_glayout->addWidget(value0_exp_label, row++, 0);
            stage_glayout->addWidget(_value0_lineEdit, row++, 0);
            add_ops(_inv0_comboBox, _logic_comboBox);

            stage_glayout->addItem(new QSpacerItem(0, 10), row++, 0);

            stage_glayout->addWidget(pattern1_label, row++, 0);
            stage_glayout->addWidget(value1_ext32_exp_label, row++, 0);
            stage_glayout->addWidget(_value1_ext32_lineEdit, row++, 0);
            stage_glayout->addWidget(value1_exp_label, row++, 0);
            stage_glayout->addWidget(_value1_lineEdit, row++, 0);
            add_ops(_inv1_comboBox, nullptr);

            connect(_value0_ext32_lineEdit, SIGNAL(editingFinished()), this, SLOT(value_changed()));
            connect(_value1_ext32_lineEdit, SIGNAL(editingFinished()), this, SLOT(value_changed()));
        }
        else {
            stage_glayout->addWidget(value0_exp_label, row++, 0);
            stage_glayout->addWidget(_value0_lineEdit, row++, 0);
            add_ops(_inv0_comboBox, _logic_comboBox);

            stage_glayout->addItem(new QSpacerItem(0, 10), row++, 0);

            stage_glayout->addWidget(pattern1_label, row++, 0);
            stage_glayout->addWidget(value1_exp_label, row++, 0);
            stage_glayout->addWidget(_value1_lineEdit, row++, 0);
            add_ops(_inv1_comboBox, nullptr);
        }

        stage_glayout->addItem(new QSpacerItem(0, 10), row++, 0);

        // The box carries its own text, so clicking the words ticks it.
        auto contiguous_row = new QHBoxLayout();
        contiguous_row->addWidget(_contiguous_checkbox);
        contiguous_row->addStretch(1);
        stage_glayout->addLayout(contiguous_row, row++, 0);
        // Label first, as on every other row.
        auto count_row = new QHBoxLayout();
        count_row->addWidget(count_exp_label);
        count_row->addWidget(_count_spinBox);
        count_row->addStretch(1);
        count_exp_label->setBuddy(_count_spinBox);
        stage_glayout->addLayout(count_row, row++, 0);

        // The legend first, where the codes are typed.
        stage_layout->addWidget(make_legend(_stage_tabWidget));
        stage_layout->addSpacing(10);
        stage_layout->addLayout(stage_glayout);
        stage_layout->addStretch(1);

        QGroupBox *stage_groupBox = new QGroupBox(_stage_tabWidget);
        stage_groupBox->setContentsMargins(5, 15, 5, 5);
        stage_groupBox->setFlat(true);
        stage_groupBox->setStyleSheet("QGroupBox { margin-top: 0px; }");
        stage_groupBox->setLayout(stage_layout);
        _stage_groupBox_list.push_back(stage_groupBox);

        // Stages count from 1, as the stage count does.
        _stage_tabWidget->addTab((QWidget *)stage_groupBox, QString::number(i + 1));
    }

    _serial_groupBox = new QGroupBox(_widget);
    _serial_groupBox->setContentsMargins(5, 15, 5, 5);
    // Not flat: the stylesheet themes draw a group box's border either way,
    // and the System theme needs it for a frame (the stage editor has its
    // tab pane's).
    _serial_groupBox->setFlat(false);
    _serial_groupBox->setStyleSheet("QGroupBox { margin-top: 0px; }");

    _serial_start_label = new QLabel(_serial_groupBox);
    _serial_start_lineEdit = new PopupLineEdit("X X X X X X X X X X X X X X X X", _serial_groupBox);
    _serial_start_lineEdit->setFont(font);
    _fixed_font_widgets.push_back(_serial_start_lineEdit);
    _serial_start_lineEdit->setValidator(value_validator);
    _serial_start_lineEdit->setMaxLength(TriggerProbes * 2 - 1);
    _serial_start_lineEdit->setInputMask(mask);
    _serial_start_lineEdit->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);

    _serial_stop_label = new QLabel(_serial_groupBox);
    _serial_stop_lineEdit = new PopupLineEdit("X X X X X X X X X X X X X X X X", _serial_groupBox);
    _serial_stop_lineEdit->setFont(font);
    _fixed_font_widgets.push_back(_serial_stop_lineEdit);
    _serial_stop_lineEdit->setValidator(value_validator);
    _serial_stop_lineEdit->setMaxLength(TriggerProbes * 2 - 1);
    _serial_stop_lineEdit->setInputMask(mask);
    _serial_stop_lineEdit->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);

    _serial_edge_label = new QLabel(_serial_groupBox);
    _serial_edge_lineEdit = new PopupLineEdit("X X X X X X X X X X X X X X X X", _serial_groupBox);
    _serial_edge_lineEdit->setFont(font);
    _fixed_font_widgets.push_back(_serial_edge_lineEdit);
    _serial_edge_lineEdit->setValidator(value_validator);
    _serial_edge_lineEdit->setMaxLength(TriggerProbes * 2 - 1);
    _serial_edge_lineEdit->setInputMask(mask);
    _serial_edge_lineEdit->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);

    _serial_data_label = new QLabel(_serial_groupBox);
    _serial_data_comboBox = new DsComboBox(_serial_groupBox);

    for(int i = 0; i < _cur_ch_num; i++){
        _serial_data_comboBox->addItem(QString::number(i));
    }

    _serial_value_label = new QLabel(_serial_groupBox);
    _serial_value_lineEdit = new PopupLineEdit("X X X X X X X X X X X X X X X X", _serial_groupBox);
    _serial_value_lineEdit->setFont(font);
    _fixed_font_widgets.push_back(_serial_value_lineEdit);
    _serial_value_lineEdit->setMaxLength(TriggerProbes * 2 - 1);
    _serial_value_lineEdit->setInputMask(mask);
    _serial_value_lineEdit->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);

    QRegularExpression value_rx2("[10Xx ]+");
    QValidator *value_validator2 = new QRegularExpressionValidator(value_rx2, _stage_tabWidget);
    _serial_value_lineEdit->setValidator(value_validator2);

    _serial_hex_label = new QLabel(_serial_groupBox);
    _serial_hex_lineEdit = new PopupLineEdit("", _serial_groupBox);
    _serial_hex_lineEdit->setMaxLength(4);
    QRegularExpression value_rx_hex("[0-9a-fA-F]+");
    QValidator *value_validator_hex = new QRegularExpressionValidator(value_rx_hex, _stage_tabWidget);
    _serial_hex_lineEdit->setValidator(value_validator_hex);
    _serial_hex_lineEdit->setMaximumWidth(70);
    _serial_hex_lineEdit->setReadOnly(true);

    _serial_hex_checkbox = new QCheckBox();
    _serial_hex_checkbox->setStyleSheet(CheckBoxGap);

    QHBoxLayout *hex_lay = new QHBoxLayout();
    hex_lay->setSpacing(5);
    hex_lay->setContentsMargins(0,0,0,0);
    QWidget *hex_wid = new QWidget();
    hex_wid->setLayout(hex_lay);
    hex_lay->setAlignment(Qt::AlignLeft);
    hex_lay->addWidget(_serial_hex_lineEdit);
    hex_lay->addWidget(_serial_hex_checkbox);

    connect(_serial_hex_checkbox, SIGNAL(clicked(bool)), this, SLOT(on_hex_checkbox_click(bool)));
  
    _serial_bits_comboBox = new DsComboBox(_serial_groupBox);

    for(int i = 1; i <= 16; i++){
        _serial_bits_comboBox->addItem(QString::number(i));
    }

    QVBoxLayout *serial_layout = new QVBoxLayout();
    QGridLayout *serial_glayout = new QGridLayout();
    serial_glayout->setVerticalSpacing(5);

    // One column, as on the stage page, so the page is as wide as a pattern
    // field. The three flags form a table: the bit rulers head the column
    // once (both halves with 32 channels, in the order of each flag's
    // fields), and each flag's fields sit under its name.
    auto add_ruler = [&](const char *text) {
        QLabel *ruler = new QLabel(text, _serial_groupBox);
        ruler->setFont(font);
        _fixed_font_widgets.push_back(ruler);
        serial_glayout->addWidget(ruler, row++, 0, 1, 2);
    };
    auto add_flag = [&](QLabel *label, PopupLineEdit *ext32, PopupLineEdit *field) {
        // A little more room above a name than below it, so it reads with
        // its own fields rather than the ones above.
        if (label != _serial_start_label)
            serial_glayout->addItem(new QSpacerItem(0, 2), row++, 0);
        serial_glayout->addWidget(label, row++, 0, 1, 2);
        if (ext32)
            serial_glayout->addWidget(ext32, row++, 0, 1, 2);
        serial_glayout->addWidget(field, row++, 0, 1, 2);
    };

    row = 0;
    if (_cur_ch_num == 32) {
        _serial_start_ext32_lineEdit = new PopupLineEdit("X X X X X X X X X X X X X X X X", _serial_groupBox);
        _serial_start_ext32_lineEdit->setFont(font);
        _fixed_font_widgets.push_back(_serial_start_ext32_lineEdit);
        _serial_start_ext32_lineEdit->setValidator(value_validator);
        _serial_start_ext32_lineEdit->setMaxLength(TriggerProbes * 2 - 1);
        _serial_start_ext32_lineEdit->setInputMask(mask);
        _serial_start_ext32_lineEdit->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);

        _serial_stop_ext32_lineEdit = new PopupLineEdit("X X X X X X X X X X X X X X X X", _serial_groupBox);
        _serial_stop_ext32_lineEdit->setFont(font);
        _fixed_font_widgets.push_back(_serial_stop_ext32_lineEdit);
        _serial_stop_ext32_lineEdit->setValidator(value_validator);
        _serial_stop_ext32_lineEdit->setMaxLength(TriggerProbes * 2 - 1);
        _serial_stop_ext32_lineEdit->setInputMask(mask);
        _serial_stop_ext32_lineEdit->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);

        _serial_edge_ext32_lineEdit = new PopupLineEdit("X X X X X X X X X X X X X X X X", _serial_groupBox);
        _serial_edge_ext32_lineEdit->setFont(font);
        _fixed_font_widgets.push_back(_serial_edge_ext32_lineEdit);
        _serial_edge_ext32_lineEdit->setValidator(value_validator);
        _serial_edge_ext32_lineEdit->setMaxLength(TriggerProbes * 2 - 1);
        _serial_edge_ext32_lineEdit->setInputMask(mask);
        _serial_edge_ext32_lineEdit->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);

        connect(_serial_start_ext32_lineEdit, SIGNAL(editingFinished()), this, SLOT(value_changed()));
        connect(_serial_stop_ext32_lineEdit, SIGNAL(editingFinished()), this, SLOT(value_changed()));
        connect(_serial_edge_ext32_lineEdit, SIGNAL(editingFinished()), this, SLOT(value_changed()));
    }
    const bool ext32 = _cur_ch_num == 32;
    if (ext32)
        add_ruler("31 --------- 24 23 --------- 16");
    add_ruler("15 ---------- 8 7 ----------- 0");
    add_flag(_serial_start_label, ext32 ? _serial_start_ext32_lineEdit : nullptr, _serial_start_lineEdit);
    add_flag(_serial_stop_label, ext32 ? _serial_stop_ext32_lineEdit : nullptr, _serial_stop_lineEdit);
    add_flag(_serial_edge_label, ext32 ? _serial_edge_ext32_lineEdit : nullptr, _serial_edge_lineEdit);
    serial_glayout->addItem(new QSpacerItem(0, 10), row++, 0);

    _serial_data_label->setBuddy(_serial_data_comboBox);
    _serial_value_label->setBuddy(_serial_value_lineEdit);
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
    serial_glayout->addWidget(_serial_hex_label, row, 0);
    serial_glayout->addWidget(hex_wid, row++, 1);
    serial_glayout->setColumnStretch(1, 1);

    serial_layout->addWidget(make_legend(_serial_groupBox));
    serial_layout->addSpacing(10);
    serial_layout->addLayout(serial_glayout);
    serial_layout->addStretch(1);

    _serial_groupBox->setLayout(serial_layout); 

    // Tab through the page as it reads: the upper-half fields and the bit
    // count are created after the rest.
    // (The upper-half pointers are only set with 32 channels.)
    QList<QWidget *> serial_order;
    if (ext32)
        serial_order << _serial_start_ext32_lineEdit << _serial_start_lineEdit
                     << _serial_stop_ext32_lineEdit << _serial_stop_lineEdit
                     << _serial_edge_ext32_lineEdit << _serial_edge_lineEdit;
    else
        serial_order << _serial_start_lineEdit << _serial_stop_lineEdit << _serial_edge_lineEdit;
    serial_order << _serial_data_comboBox << _serial_bits_comboBox << _serial_value_lineEdit
                 << _serial_hex_lineEdit << _serial_hex_checkbox;
    for (int i = 1; i < serial_order.size(); i++)
        QWidget::setTabOrder(serial_order.at(i - 1), serial_order.at(i));

    connect(_serial_start_lineEdit, SIGNAL(editingFinished()), this, SLOT(value_changed()));
    connect(_serial_stop_lineEdit, SIGNAL(editingFinished()), this, SLOT(value_changed()));
    connect(_serial_edge_lineEdit, SIGNAL(editingFinished()), this, SLOT(value_changed()));
    connect(_serial_value_lineEdit, SIGNAL(editingFinished()), this, SLOT(value_changed()));

    connect(_serial_value_lineEdit, SIGNAL(textChanged(const QString&)), 
                this, SLOT(on_serial_value_changed(const QString&)));

    connect(_serial_hex_lineEdit, SIGNAL(editingFinished()), 
                this, SLOT(on_serial_hex_changed()));

    // In AdvPage order. A rebuild (another channel count) keeps the page and
    // the stage tabs the trigger type and stage count call for.
    _adv_pages->addWidget(_stage_tabWidget);
    _adv_pages->addWidget(_serial_groupBox);
    _adv_pages->setCurrentIndex(_serial_radioButton->isChecked() ? SerialPage : StagePage);
    update_stage_tabs();
    update_tab_order();

    UpdateFont();
}

void TriggerDock::update_tab_order()
{
    // Tab goes down the page as it reads. The widgets were created in
    // another order: the stage editor before the bus editor above it, and in
    // each stage the logic and the counter before the patterns. (The serial
    // page sets its own order.)
    QList<QWidget *> order;
    order << stages_comboBox;
    if (_bus_group)
        order << _bus_combo << _bus_pattern_combo << _bus_value << _bus_apply << _bus_clear;
    order << _stage_tabWidget;
    for (int i = 0; i < _value0_lineEdit_list.size(); i++) {
        if (auto high = ext32_field(_value0_ext32_lineEdit_list, i))
            order << high;
        order << _value0_lineEdit_list.at(i) << _inv0_comboBox_list.at(i) << _logic_comboBox_list.at(i);
        if (auto high = ext32_field(_value1_ext32_lineEdit_list, i))
            order << high;
        order << _value1_lineEdit_list.at(i) << _inv1_comboBox_list.at(i)
              << _contiguous_checkbox_list.at(i) << _count_spinBox_list.at(i);
    }
    for (int i = 1; i < order.size(); i++)
        QWidget::setTabOrder(order.at(i - 1), order.at(i));
}

void TriggerDock::lineEdit_highlight(PopupLineEdit *dst) {
    if (dst == NULL)
        return;

    QTextCharFormat fmt;
    fmt.setForeground(view::View::Red);
    QList<QInputMethodEvent::Attribute> attributes;
    for (int i = 0; i < dst->text().size(); i++) {
        if (dst->text().at(i) != 'X' && dst->text().at(i) != ' ')
            attributes.append(QInputMethodEvent::Attribute(QInputMethodEvent::TextFormat, i-dst->cursorPosition(), 1, fmt));
    }
    QInputMethodEvent event(QString(), attributes);
    QCoreApplication::sendEvent(dst, &event);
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

void TriggerDock::on_hex_checkbox_click(bool ck)
{
   _serial_hex_lineEdit->setReadOnly(!ck);
   if (ck){
       _serial_hex_lineEdit->setFocus();
   }
}

void TriggerDock::on_serial_value_changed(const QString &v)
{
    if (_is_serial_val_setting)
        return;

    QString s(v);
    s = s.replace(" ", "").toLower();
    _serial_hex_lineEdit->setText("");

    if (s != "" && s.indexOf("x") == -1)
    { 
        char *buf = s.toLocal8Bit().data();
        int len = s.length();
        unsigned long val = 0;

        if (len == 16)
        {
            for (int i=0; i<len; i++)
            { 
                if (*(buf+i) == '1'){
                    val += 1 << (len - i - 1);
                }
            }

            char tmp[10];
            sprintf(tmp, "%02lX", val);
            _serial_hex_lineEdit->setText(QString(tmp));
        }       
    }
}

void TriggerDock::on_serial_hex_changed()
{
    if (_is_serial_val_setting)
        return;
    
    _is_serial_val_setting = true;

    QString s = _serial_hex_lineEdit->text();
    _serial_hex_lineEdit->setText(s.toUpper());

    if (s.length() <= 4)
    {
        while (s.length() < 4){
            s = "0" + s;
        }
        
        const char *str = s.toLocal8Bit().data();
        char *endptr = NULL;
        unsigned long val = strtoul(str, &endptr, 16);
        char buffer[18];
        AnnotationResTable::decimalToBinString(val, 16, buffer, sizeof(buffer));
        _serial_value_lineEdit->setText(QString(buffer));
    }

    _is_serial_val_setting = false;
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
    t.serial.channel = _serial_data_comboBox->currentText().toInt();
    t.serial.bits = _serial_bits_comboBox->currentText().toInt();
    t.serial.value = _serial_value_lineEdit->text().remove(QLatin1Char(' ')).toUpper();

    return t;
}

void TriggerDock::control_changed()
{
    update_bus_editor();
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
    QFont font = this->font();
    font.setPointSizeF(AppConfig::Instance().appOptions.fontSize);
    font.setPointSizeF(font.pointSizeF() + 1);
    this->parentWidget()->setFont(font);
    
    _adv_pages->setFont(font);
    _adv_pages->widget(0)->setFont(font);
    _adv_pages->widget(1)->setFont(font);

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

    // The serial page takes the height its one-column layout needs (it used
    // to be a fixed estimate).
    update_bus_metrics();
    update_min_width();
}

} // namespace dock
} // namespace pv
