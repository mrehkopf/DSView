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


#ifndef DSVIEW_PV_TRIGGERDOCK_H
#define DSVIEW_PV_TRIGGERDOCK_H

#include <QDockWidget>
#include <QPushButton>
#include <QLabel>
#include <QRadioButton>
#include <QSlider>
#include <QGroupBox>
#include <QCheckBox>
#include <QTableWidget>
#include <QJsonObject>

#include <QVector>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QScrollArea>
#include <QTabWidget>
#include <vector>
#include "../ui/dscombobox.h"
#include "../interface/icallbacks.h"
#include "../ui/uimanager.h"
#include "keywordlineedit.h"
#include "../trigger/decoderbus.h"

namespace pv {

class SigSession;

namespace dock {

// The advanced and serial editors, one shown at a time (triggerdock.cpp).
class PageStack;

class TriggerDock : public QScrollArea, public IUiWindow
{
    Q_OBJECT

private:
    static const int MinTrigPosition;

public:
    TriggerDock(QWidget *parent, SigSession *session);
    ~TriggerDock();

    // As wide as the stage and bus editors (see update_min_width()).
    QSize sizeHint() const override;

    void update_view();

    QJsonObject get_session();
    void set_session(QJsonObject ses);

    void device_updated();

    void try_commit_trigger();

    // Control interface (pv/control). Patterns map a channel index to one of
    // X 0 1 R F C; a missing channel means X.
    struct ControlStage
    {
        trigger::ChannelPattern pattern[2];
        bool    negate[2];
        bool    or_logic;
        bool    contiguous;
        int     count;

        ControlStage();
    };

    struct ControlSerial
    {
        trigger::ChannelPattern start;
        trigger::ChannelPattern stop;
        trigger::ChannelPattern clock;
        int     channel;
        int     bits;
        QString value;  // 16 symbols of 0 1 X, bit 15 first
    };

    struct ControlTrigger
    {
        int     mode;   // SIMPLE_TRIGGER, ADV_TRIGGER or SERIAL_TRIGGER
        int     position;
        trigger::ChannelPattern simple;
        QVector<ControlStage> stages;   // the active stages
        ControlSerial serial;
    };

    ControlTrigger control_trigger() const;
    // These expect values checked against the limits below. Set the mode
    // last: changing the stage count enables the advanced widgets.
    void set_control_position(int position);
    void set_control_simple(const trigger::ChannelPattern &conditions);
    void set_control_stages(const QVector<ControlStage> &stages);
    void set_control_mode(int mode);
    int  trigger_channel_count() const { return _cur_ch_num; }
    int  max_position() const;
    // Whether the advanced and serial triggers can be used; if not, why.
    bool advanced_available(QString &reason) const;
    // Enabled channels that can be part of a trigger.
    QSet<int> trigger_channels() const;

signals:
    void trigger_changed();

private:
    void retranslateUi();
    void reStyle();

    void setup_adv_tab();
    void lineEdit_highlight(PopupLineEdit *dst);
    void setup_bus_editor();
    void set_bus_status(const QString &message, const QString &warning = QString());
    void change_bus_pattern(bool clear);
    trigger::ChannelPattern simple_pattern() const;
    trigger::ChannelPattern bus_target_pattern() const;
    QSet<int> available_bus_channels() const;
    QSet<int> untriggerable_bus_channels() const;
    QString bus_partial_warning(const trigger::BusMapping &mapping, const QSet<int> &untriggerable) const;
    QString bus_value_error(trigger::BusValueError error) const;
    void update_trigger_mode();
    // A pattern from a low (channels 0-15) and an optional high (16-31) field.
    trigger::ChannelPattern read_pattern(PopupLineEdit *low, PopupLineEdit *high) const;
    void write_pattern(PopupLineEdit *low, PopupLineEdit *high, const trigger::ChannelPattern &pattern);
    PopupLineEdit *ext32_field(const QVector<PopupLineEdit *> &list, int i) const;
    void control_changed();

      /*
     * commit trigger setting
     * return 0: simple trigger
     *        1: advanced trigger
     */
    bool commit_trigger();

    //IUiWindow
    void UpdateLanguage() override;
    void UpdateTheme() override;
    void UpdateFont() override;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private slots:
    void simple_trigger();
    void clear_all_triggers();
    void adv_trigger();
    void serial_trigger();
    void widget_enable(int index);
    void value_changed();
    void on_hex_checkbox_click(bool ck);
    void on_serial_value_changed(const QString &v);
    void on_serial_hex_changed();
    void update_bus_editor();
    void update_bus_status();
    void apply_bus_value();
    void clear_bus_value();
    void on_simple_trigger_changed();

private:
    enum AdvPage { StagePage = 0, SerialPage = 1 };
    // The bus group's grid row for the status line.
    static const int BusStatusRow = 3;

    // Whether the advanced and serial triggers can be used with the current
    // device; if not, reason says why, in the UI language.
    bool trigger_modes_available(QString &reason) const;
    void update_mode_availability();
    void enter_adv_mode(int page);
    // "Triggers on: ..." for the simple trigger, with Clear all.
    void update_summary();
    // The X/0/1/R/F/C legend, one line per code, in the UI language.
    QStringList legend_lines() const;
    // A legend for a stage or the serial page: each code beside its meaning,
    // levels in one column and edges in the other.
    QWidget *make_legend(QWidget *parent);
    void update_legends();
    // Shows only the controls the chosen trigger type uses.
    void update_mode_sections();
    // Keeps the dock at least as wide as what it shows, so it never scrolls
    // sideways (font size and language included), and sets the width it asks
    // for: the stage editor's.
    void update_min_width();
    // Sizes that depend on the font: the bus group's title room and the
    // value field's minimum width.
    void update_bus_metrics();
    // The lines kept for the bus status and the trigger summary, at the
    // dock's width.
    void update_text_reserves();
    QString summary_sample() const;
    // The bus editor, or the line that stands in for it without a Parallel
    // decoder.
    void update_bus_visibility();
    // What screen readers announce for fields whose visible label doesn't
    // say it all: stage, pattern and channel range.
    void update_accessible_names();
    // A tab for each active stage, and none at all for a single stage.
    void update_stage_tabs();
    void update_stage_tabs_style();
    // Tab through the stage count, the bus editor and the stage editor in
    // the order they appear.
    void update_tab_order();

    SigSession *_session;

    int _cur_ch_num;
    QWidget *_widget;

    // The trigger type: simple, advanced (stages) or serial. The advanced
    // and serial editors are the two pages of _adv_pages, and these
    // buttons pick the page, so the type is always the one chosen here.
    QRadioButton *_simple_radioButton;
    QRadioButton *_adv_radioButton;
    QRadioButton *_serial_radioButton;
    // Why the advanced and serial triggers can't be chosen, when they can't.
    QLabel *_mode_note;
    QWidget *_summary_row;
    QLabel *_summary_label;
    QPushButton *_clear_all_button;

    QGroupBox *_bus_group;
    DsComboBox *_bus_combo;
    DsComboBox *_bus_pattern_combo;
    QLineEdit *_bus_value;
    QPushButton *_bus_apply;
    QPushButton *_bus_clear;
    QLabel *_bus_target;
    QLabel *_bus_status;
    QLabel *_bus_hint;
    QVector<trigger::DecoderBus> _buses;
    bool _applying_bus;

    QLabel *_position_label;
    PopupLineEdit *_position_spinBox;
    QSlider *_position_slider;

    QLabel *_stages_label;
    DsComboBox *stages_comboBox;

    QTabWidget *_stage_tabWidget;

    QVector <QGroupBox *> _stage_groupBox_list;
    QVector <QLabel *> _pattern0_label_list;
    QVector <QLabel *> _pattern1_label_list;
    QVector <QLabel *>    _mu_label_list;
    QVector <DsComboBox *> _logic_comboBox_list;
    QVector <PopupLineEdit *> _value0_lineEdit_list;
    QVector <PopupLineEdit *> _value0_ext32_lineEdit_list;
    QVector <PopupLineEdit *> _count_spinBox_list;
    QVector <DsComboBox *> _inv0_comboBox_list;
    QVector <PopupLineEdit *> _value1_lineEdit_list;
    QVector <PopupLineEdit *> _value1_ext32_lineEdit_list;
    QVector <DsComboBox *> _inv1_comboBox_list;
    QVector <QCheckBox *> _contiguous_checkbox_list;

    // The stage editor and the serial editor, as tall as the one shown.
    PageStack *_adv_pages;
    QGroupBox *_serial_groupBox;
    QLabel *_serial_start_label;
    PopupLineEdit *_serial_start_lineEdit;
    PopupLineEdit *_serial_start_ext32_lineEdit;
    QLabel *_serial_stop_label;
    PopupLineEdit *_serial_stop_lineEdit;
    PopupLineEdit *_serial_stop_ext32_lineEdit;
    QLabel *_serial_edge_label;
    PopupLineEdit *_serial_edge_lineEdit;
    PopupLineEdit *_serial_edge_ext32_lineEdit;
    QLabel *_serial_data_label;
    DsComboBox *_serial_data_comboBox;
    QLabel *_serial_value_label;
    PopupLineEdit *_serial_value_lineEdit;
    DsComboBox *_serial_bits_comboBox;
    QLabel *_serial_hex_label;
    PopupLineEdit *_serial_hex_lineEdit;
    QCheckBox *_serial_hex_checkbox;

    QLabel *_data_bits_label;
    bool    _is_serial_val_setting;

    QVector <QLabel *>  _count_exp_label_list;
    // Every legend's labels (stages and serial page), by line of
    // legend_lines().
    struct LegendEntry
    {
        QLabel *code;
        QLabel *meaning;
        int     line;
    };
    QVector <LegendEntry> _legend_entries;
    // Pattern fields and bit rulers: all in the fixed-width font.
    QVector <QWidget *> _fixed_font_widgets;
    int _preferred_width;
    // Never shown: measures texts for update_text_reserves().
    QLabel *_measure_label;

};

} // namespace dock
} // namespace pv

#endif // DSVIEW_PV_TRIGGERDOCK_H
