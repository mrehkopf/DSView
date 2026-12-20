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

#include <QAction>
#include <QTabBar>
#include <QChildEvent>
#include <QButtonGroup>
#include <QFileDialog>
#include <QMessageBox>
#include <QMenu>
#include <QMenuBar>
#include <QStatusBar>
#include <QVBoxLayout>
#include <QWidget>
#include <QDesktopServices>
#include <QKeyEvent>
#include <QEvent>
#include <QtGlobal>
#include <QApplication>
#include <QStandardPaths>
#include <QScreen>
#include <QStyle>
#include <QTimer>
#include <libusb-1.0/libusb.h>
#include <QGuiApplication>
#include <QTextStream>
#include <QJsonValue>
#include <QJsonArray>
#include <functional>
#include <algorithm>
#include "utility/formatting.h"

//include with qt5
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
#include <QDesktopWidget>
#endif

#include "mainwindow.h"

#include "data/logicsnapshot.h"
#include "data/dsosnapshot.h"
#include "data/analogsnapshot.h"

#include "dialogs/about.h"
#include "dialogs/deviceoptions.h"
#include "dialogs/storeprogress.h"
#include "dialogs/waitingdialog.h"
#include "dialogs/regionoptions.h"

#include "toolbars/samplingbar.h"
#include "toolbars/trigbar.h"
#include "toolbars/filebar.h"
#include "toolbars/logobar.h"
#include "toolbars/titlebar.h"

#include "dock/triggerdock.h"
#include "dock/dsotriggerdock.h"
#include "dock/measuredock.h"
#include "dock/searchdock.h"
#include "dock/protocoldock.h"

#include "view/view.h"
#include "view/trace.h"
#include "view/signal.h"
#include "view/dsosignal.h"
#include "view/logicsignal.h"
#include "view/analogsignal.h"

/* __STDC_FORMAT_MACROS is required for PRIu64 and friends (in C++). */
#include <inttypes.h>
#include <stdint.h>
#include <stdarg.h>
#include <glib.h>
#include <list>
#include "ui/msgbox.h"
#include "config/appconfig.h"
#include "appcontrol.h"
#include "dsvdef.h"
#include "appcontrol.h"
#include "utility/encoding.h"
#include "utility/path.h"
#include "log.h"
#include "sigsession.h"
#include "deviceagent.h"
#include <stdlib.h>
#include "ZipMaker.h"
#include "ui/langresource.h"
#include "mainframe.h"
#include "dsvdef.h"
#include <thread>
#include "ui/uimanager.h"
#include "control/controlmode.h"
#include "control/controlserver.h"

namespace pv
{

    namespace{
        QString tmp_file;

        // Bump this when the built-in dock layout changes so a windowState
        // saved under an older layout is not restored over the new one.
        const int DOCK_LAYOUT_VERSION = 1;

        // A stacked analyzer as saved in a session, to find it again on load
        struct SavedStackingAnalyzer
        {
            ds_device_handle handle = NULL_HANDLE;
            QString name;
            QString unique_id;
        };

        // Finds a connected device for each saved analyzer, NULL_HANDLE where
        // there is none. Analyzers of one model share a name, so each device is
        // claimed by at most one analyzer: by unique id first, then by handle
        // (still valid within one run), then by name for analyzers saved
        // without a unique id.
        std::vector<ds_device_handle> match_stacking_analyzers(const std::vector<SavedStackingAnalyzer> &saved)
        {
            std::vector<ds_device_handle> matched(saved.size(), NULL_HANDLE);

            ds_device_base_info *devices = NULL;
            int device_count = 0;
            if (ds_get_device_list(&devices, &device_count) != SR_OK || devices == NULL)
                return matched;

            std::vector<bool> claimed(device_count, false);
            for (int pass = 0; pass < 3; pass++){
                for (size_t a = 0; a < saved.size(); a++){
                    if (matched[a] != NULL_HANDLE)
                        continue;

                    for (int i = 0; i < device_count; i++){
                        if (claimed[i])
                            continue;

                        const ds_device_base_info *dev = devices + i;
                        bool match = false;
                        if (pass == 0)
                            match = !saved[a].unique_id.isEmpty() &&
                                    QString::fromLocal8Bit(dev->unique_id) == saved[a].unique_id;
                        else if (pass == 1)
                            match = saved[a].handle != NULL_HANDLE && dev->handle == saved[a].handle;
                        else
                            match = saved[a].unique_id.isEmpty() &&
                                    QString::fromLocal8Bit(dev->name) == saved[a].name;

                        if (match){
                            matched[a] = dev->handle;
                            claimed[i] = true;
                            break;
                        }
                    }
                }
            }

            g_free(devices);
            return matched;
        }

        // The demo device, which DSView waits on while a stacking master is unplugged
        ds_device_handle demo_device_handle()
        {
            ds_device_base_info *devices = NULL;
            int count = 0;
            ds_device_handle demo = NULL_HANDLE;

            if (ds_get_device_list(&devices, &count) != SR_OK || devices == NULL)
                return NULL_HANDLE;

            for (int i = 0; i < count && demo == NULL_HANDLE; i++){
                ds_device_full_info info;
                if (ds_get_device_info_by_handle(devices[i].handle, &info) == SR_OK &&
                    info.dev_type == DEV_TYPE_DEMO)
                    demo = devices[i].handle;
            }

            g_free(devices);
            return demo;
        }

        // Stores an analyzer's device name and unique id under the given keys:
        // the listed device's, or the ones the stacking setup kept for an
        // analyzer that is unplugged
        void save_stacking_identity(const ds_device_base_info *devices,
                                    int device_count,
                                    const LogicStackingConfig &stacking,
                                    int analyzer,
                                    QJsonObject &obj,
                                    const QString &name_key,
                                    const QString &unique_id_key)
        {
            const ds_device_handle handle = stacking.analyzer_handle(analyzer);

            for (int i = 0; devices != NULL && handle != NULL_HANDLE && i < device_count; i++){
                if (devices[i].handle == handle){
                    obj[name_key] = QString::fromLocal8Bit(devices[i].name);
                    obj[unique_id_key] = QString::fromLocal8Bit(devices[i].unique_id);
                    return;
                }
            }

            if (!stacking.analyzer_unique_id(analyzer).isEmpty()){
                obj[name_key] = stacking.analyzer_name(analyzer);
                obj[unique_id_key] = stacking.analyzer_unique_id(analyzer);
            }
        }

        // Apply a session's per-channel analog settings, but only those the
        // session actually stores. The same sr_channel objects are shared by
        // every work mode, so a LOGIC session (which has no vdiv/vfactor/...)
        // must not zero them: on a device offering both LOGIC and DSO, channels
        // 0 and 1 then entered DSO mode with vfactor 0 and tripped
        // dslDial::set_factor()'s assertion.
        void load_probe_analog_settings(sr_channel *probe, const QJsonObject &obj)
        {
            if (obj.contains("vdiv") && obj["vdiv"].toDouble() > 0)
                probe->vdiv = obj["vdiv"].toDouble();
            if (obj.contains("coupling"))
                probe->coupling = obj["coupling"].toDouble();
            if (obj.contains("vfactor") && obj["vfactor"].toDouble() > 0)
                probe->vfactor = obj["vfactor"].toDouble();
            if (obj.contains("trigValue"))
                probe->trig_value = obj["trigValue"].toDouble();
            if (obj.contains("mapUnit"))
                probe->map_unit = g_strdup(obj["mapUnit"].toString().toStdString().c_str());
            if (obj.contains("mapMin"))
                probe->map_min = obj["mapMin"].toDouble();
            if (obj.contains("mapMax"))
                probe->map_max = obj["mapMax"].toDouble();
        }
    }

    MainWindow::MainWindow(toolbars::TitleBar *title_bar, QWidget *parent)
        : QMainWindow(parent)
    {
        _msg = NULL;
        _frame = parent;
        _restoring_dock_layout = false;
        _control_server = NULL;

        assert(title_bar);
        assert(_frame);

        _title_bar = title_bar;

        _session = AppControl::Instance()->GetSession();
        _session->set_callback(this);
        _device_agent = _session->get_device();
        _session->add_msg_listener(this);

        _is_auto_switch_device = false;
        _is_save_confirm_msg = false;
        _control_quitting = false;

        _stacking_return_timer.setSingleShot(true);
        connect(&_stacking_return_timer, &QTimer::timeout, this, [this](){
            on_stacking_return_timeout();
        });

        _pattern_mode = "random";

        setup_ui();

        // After setup_ui(): the server registers its message listener after
        // ours, and the first device is already open.
        if (control::ControlMode::ServerEnabled())
        {
            _control_server = new control::ControlServer(_session, this, _sampling_bar, _trigger_widget, _protocol_widget, this);

            if (!_control_server->listen(control::ControlMode::ServerName())
                && control::ControlMode::IsHeadless())
            {
                // Nothing else can reach a headless DSView.
                dsv_err("No control server, exiting.");
                QTimer::singleShot(0, qApp, [](){ QCoreApplication::exit(2); });
            }
        }

        setContextMenuPolicy(Qt::NoContextMenu);

        _key_vaild = false;
        _last_key_press_time = high_resolution_clock::now();

        update_title_bar_text();
    }

    void MainWindow::setup_ui()
    {
        setObjectName(QString::fromUtf8("MainWindow"));
        setContentsMargins(0, 0, 0, 0);
        layout()->setSpacing(0);

        // Setup the central widget
        _central_widget = new QWidget(this);
        _vertical_layout = new QVBoxLayout(_central_widget);
        _vertical_layout->setSpacing(0);
        _vertical_layout->setContentsMargins(0, 0, 0, 0);
        setCentralWidget(_central_widget);

        // Setup the sampling bar
        _sampling_bar = new toolbars::SamplingBar(_session, this);        
        _sampling_bar->setObjectName("sampling_bar");
        _trig_bar = new toolbars::TrigBar(_session, this);
        _trig_bar->setObjectName("trig_bar");
        _file_bar = new toolbars::FileBar(_session, this);
        _file_bar->setObjectName("file_bar");
        _logo_bar = new toolbars::LogoBar(_session, this);
        _logo_bar->setObjectName("logo_bar");

        // trigger dock
        _trigger_dock = new QDockWidget(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIGGER_DOCK_TITLE), "Trigger settings"), this);
        _trigger_dock->setObjectName("trigger_dock");
        _trigger_dock->setFeatures(QDockWidget::DockWidgetMovable);
        _trigger_dock->setAllowedAreas(Qt::RightDockWidgetArea);
        _trigger_dock->setVisible(false);
        _trigger_widget = new dock::TriggerDock(_trigger_dock, _session);        
        _trigger_dock->setWidget(_trigger_widget);
        // The stages' durations use the rate the next capture uses: the
        // toolbar writes its rate to the device only at Start.
        _trigger_widget->set_sample_rate_source([this]() -> uint64_t {
            DeviceAgent *device = _session->get_device();
            if (!device->have_instance())
                return 0;
            if (device->is_external_clock())
                return device->get_sample_rate();
            return _sampling_bar->selected_sample_rate();
        });

        _dso_trigger_dock = new QDockWidget(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIGGER_DOCK_TITLE), "Trigger settings"), this);
        _dso_trigger_dock->setObjectName("dso_trigger_dock");
        _dso_trigger_dock->setFeatures(QDockWidget::DockWidgetMovable);
        _dso_trigger_dock->setAllowedAreas(Qt::RightDockWidgetArea);
        _dso_trigger_dock->setVisible(false);
        _dso_trigger_widget = new dock::DsoTriggerDock(_dso_trigger_dock, _session);
        _dso_trigger_dock->setWidget(_dso_trigger_widget);

        // Setup _view widget
        _view = new pv::view::View(_session, _sampling_bar, this);
        _vertical_layout->addWidget(_view);

        // The icon size is set by switchTheme() below, see apply_toolbar_icon_size().
        addToolBar(_sampling_bar);
        addToolBar(_trig_bar);
        addToolBar(_file_bar);
        addToolBar(_logo_bar);

        // Setup the dockWidget
        _protocol_dock = new QDockWidget(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_PROTOCOL_DOCK_TITLE), "Decode Protocol"), this);
        _protocol_dock->setObjectName("protocol_dock");
        _protocol_dock->setFeatures(QDockWidget::DockWidgetMovable);
        _protocol_dock->setAllowedAreas(Qt::RightDockWidgetArea);
        _protocol_dock->setVisible(false);
        _protocol_widget = new dock::ProtocolDock(_protocol_dock, *_view, _session);
        _protocol_dock->setWidget(_protocol_widget);

        _session->set_decoder_pannel(_protocol_widget);

        // measure dock
        _measure_dock = new QDockWidget(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MEASURE_DOCK_TITLE), "Measurement"), this);
        _measure_dock->setObjectName("measure_dock");
        _measure_dock->setFeatures(QDockWidget::DockWidgetMovable);
        _measure_dock->setAllowedAreas(Qt::RightDockWidgetArea);
        _measure_dock->setVisible(false);
        _measure_widget = new dock::MeasureDock(_measure_dock, *_view, _session);
        _measure_dock->setWidget(_measure_widget);

        // search dock
        _search_dock = new QDockWidget(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SEARCH_DOCK_TITLE), "Search..."), this);
        _search_dock->setObjectName("search_dock");
        _search_dock->setFeatures(QDockWidget::NoDockWidgetFeatures);
        _search_dock->setTitleBarWidget(new QWidget(_search_dock));
        _search_dock->setAllowedAreas(Qt::BottomDockWidgetArea);
        _search_dock->setVisible(false);

        _search_widget = new dock::SearchDock(_search_dock, *_view, _session);
        _search_dock->setWidget(_search_widget);

        // Put all the right-side docks into the same tab group instead of stacking
        // them on top of each other (which forced scrolling to reach the lower ones).
        setTabPosition(Qt::RightDockWidgetArea, QTabWidget::North);
        addDockWidget(Qt::RightDockWidgetArea, _protocol_dock);
        tabifyDockWidget(_protocol_dock, _trigger_dock);
        tabifyDockWidget(_trigger_dock, _dso_trigger_dock);
        tabifyDockWidget(_dso_trigger_dock, _measure_dock);
        addDockWidget(Qt::BottomDockWidgetArea, _search_dock);

        // event filter
        _view->installEventFilter(this);
        _sampling_bar->installEventFilter(this);
        _trig_bar->installEventFilter(this);
        _file_bar->installEventFilter(this);
        _logo_bar->installEventFilter(this);
        _dso_trigger_dock->installEventFilter(this);
        _trigger_dock->installEventFilter(this);
        _protocol_dock->installEventFilter(this);
        _measure_dock->installEventFilter(this);
        _search_dock->installEventFilter(this);

        // defaut language
        AppConfig &app = AppConfig::Instance();
        switchLanguage(app.frameOptions.language);
        switchTheme(app.frameOptions.style);

        _sampling_bar->set_view(_view);

        // event
        connect(&_event, SIGNAL(session_error()), this, SLOT(on_session_error()));
        connect(&_event, SIGNAL(signals_changed()), this, SLOT(on_signals_changed()));
        connect(&_event, SIGNAL(receive_trigger(quint64)), this, SLOT(on_receive_trigger(quint64)));
        connect(&_event, SIGNAL(frame_ended()), this, SLOT(on_frame_ended()), Qt::DirectConnection);
        connect(&_event, SIGNAL(frame_began()), this, SLOT(on_frame_began()), Qt::DirectConnection);
        connect(&_event, SIGNAL(decode_done()), this, SLOT(on_decode_done()));
        connect(&_event, SIGNAL(data_updated()), this, SLOT(on_data_updated()));
        connect(&_event, SIGNAL(cur_snap_samplerate_changed()), this, SLOT(on_cur_snap_samplerate_changed()));
        connect(&_event, SIGNAL(receive_data_len(quint64)), this, SLOT(on_receive_data_len(quint64)));
        connect(&_event, SIGNAL(trigger_message(int)), this, SLOT(on_trigger_message(int)));
        connect(&_event, &EventObject::delay_prop_msg, this, &MainWindow::on_delay_prop_msg_request);

        connect(_trigger_widget, SIGNAL(trigger_changed()), _view, SLOT(header_updated()));
        // The trigger dock's "Add a Parallel decoder": the decoder's options
        // assign its channels; the dock then offers the bus.
        connect(_trigger_widget, &dock::TriggerDock::add_parallel_decoder, this, [this]() {
            std::list<pv::data::decode::Decoder*> sub_decoders;
            _protocol_widget->add_protocol_by_id(QStringLiteral("parallel"), false, sub_decoders);
            _trigger_widget->update_view();
        });

        // view
        connect(_view, SIGNAL(cursor_update()), _measure_widget, SLOT(cursor_update()));
        connect(_view, SIGNAL(cursor_moving()), _measure_widget, SLOT(cursor_moving()));
        connect(_view, SIGNAL(cursor_moved()), _measure_widget, SLOT(reCalc()));
        connect(_view, SIGNAL(marker_cursors_changed()), _measure_widget, SLOT(marker_cursors_changed()));
        connect(_view, SIGNAL(prgRate(int)), this, SIGNAL(prgRate(int)));
        connect(_view, SIGNAL(auto_trig(int)), _dso_trigger_widget, SLOT(auto_trig(int)));

        // trig_bar
        connect(_trig_bar, SIGNAL(sig_protocol(bool)), this, SLOT(on_protocol(bool)));
        connect(_trig_bar, SIGNAL(sig_trigger(bool)), this, SLOT(on_trigger(bool)));
        connect(_trig_bar, SIGNAL(sig_measure(bool)), this, SLOT(on_measure(bool)));
        connect(_trig_bar, SIGNAL(sig_search(bool)), this, SLOT(on_search(bool)));
        connect(_trig_bar, SIGNAL(sig_setTheme(QString)), this, SLOT(switchTheme(QString)));
        connect(_trig_bar, SIGNAL(sig_show_lissajous(bool)), _view, SLOT(show_lissajous(bool)));
        connect(_trig_bar, &toolbars::TrigBar::sig_dso_split, _view, &view::View::set_dso_split_channels);
        connect(_trig_bar, &toolbars::TrigBar::sig_go_begin, _view, &view::View::scroll_to_begin);
        connect(_trig_bar, &toolbars::TrigBar::sig_go_trigger, _view, &view::View::scroll_to_trigger);
        connect(_trig_bar, &toolbars::TrigBar::sig_go_end, _view, &view::View::scroll_to_end);

        // file toolbar
        connect(_file_bar, SIGNAL(sig_load_file(QString)), this, SLOT(on_load_file(QString)));
        connect(_file_bar, SIGNAL(sig_save()), this, SLOT(on_save()));
        connect(_file_bar, SIGNAL(sig_export()), this, SLOT(on_export()));
        connect(_file_bar, SIGNAL(sig_screenShot()), this, SLOT(on_screenShot()), Qt::QueuedConnection);
        connect(_file_bar, SIGNAL(sig_load_session(QString)), this, SLOT(on_load_session(QString)));
        connect(_file_bar, SIGNAL(sig_store_session(QString)), this, SLOT(on_store_session(QString)));

        // logobar
        connect(_logo_bar, SIGNAL(sig_open_doc()), this, SLOT(on_open_doc()));

        connect(_protocol_widget, SIGNAL(protocol_updated()), this, SLOT(on_signals_changed()));

        // SamplingBar
        connect(_sampling_bar, SIGNAL(sig_store_session_data()), this, SLOT(on_save()));

        //
        connect(_dso_trigger_widget, SIGNAL(set_trig_pos(int)), _view, SLOT(set_trig_pos(int)));

        _delay_prop_msg_timer.SetCallback(std::bind(&MainWindow::on_delay_prop_msg, this));
 
        _logo_bar->set_mainform_callback(this);

        // Try load from file.
        QString ldFileName(AppControl::Instance()->_open_file_name.c_str());
        if (ldFileName != "")
        {   
            std::string file_name = pv::path::ToUnicodePath(ldFileName);

            if (QFile::exists(ldFileName))
            {              
                dsv_info("Auto load file:%s", file_name.c_str());
                tmp_file = ldFileName;
            }
            else
            {
                dsv_err("file is not exists:%s", file_name.c_str());
                MsgBox::Show(L_S(STR_PAGE_MSG, S_ID(IDS_MSG_OPEN_FILE_ERROR), "Open file error!"), ldFileName, NULL);
            }
        }

        on_load_device_first();
    }

    void MainWindow::on_load_device_first()
    {
        if (tmp_file != ""){
            on_load_file(tmp_file);
            tmp_file = "";
        }
        else{
            _session->set_default_device();
        }
    }

    void MainWindow::retranslateUi()
    {
        _trigger_dock->setWindowTitle(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIGGER_DOCK_TITLE), "Trigger settings"));
        _dso_trigger_dock->setWindowTitle(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_TRIGGER_DOCK_TITLE), "Trigger settings"));
        _protocol_dock->setWindowTitle(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_PROTOCOL_DOCK_TITLE), "Decode Protocol"));
        _measure_dock->setWindowTitle(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MEASURE_DOCK_TITLE), "Measurement"));
        _search_dock->setWindowTitle(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SEARCH_DOCK_TITLE), "Search..."));
    }

    void MainWindow::on_load_file(QString file_name)
    {
        try
        {
            if (_device_agent->is_hardware()){
                save_config();
            }

            _session->set_file(file_name);
        }
        catch (QString e)
        {   
            QString strMsg(L_S(STR_PAGE_MSG, S_ID(IDS_MSG_FAIL_TO_LOAD), "Failed to load "));
            strMsg += file_name;
            MsgBox::Show(strMsg);
            _session->set_default_device();
        }
    }

    void MainWindow::session_error()
    {
        _event.session_error();
    }

    void MainWindow::session_save()
    {
        save_config();
    }

    void MainWindow::on_session_error()
    {
        QString title;
        QString details;
        QString ch_status = "";

        switch (_session->get_error())
        {
        case SigSession::Hw_err:
            dsv_info("MainWindow::on_session_error(),Hw_err, stop capture");
            _session->stop_capture();
            title = L_S(STR_PAGE_MSG, S_ID(IDS_MSG_HARDWARE_ERROR), "Hardware Operation Failed");
            details = L_S(STR_PAGE_MSG, S_ID(IDS_MSG_HARDWARE_ERROR_DET), 
                      "Please replug device to refresh hardware configuration!");
            break;
        case SigSession::Malloc_err:
            dsv_info("MainWindow::on_session_error(),Malloc_err, stop capture");
            _session->stop_capture();
            title = L_S(STR_PAGE_MSG, S_ID(IDS_MSG_MALLOC_ERROR), "Malloc Error");
            details = L_S(STR_PAGE_MSG, S_ID(IDS_MSG_MALLOC_ERROR_DET), 
                      "Memory is not enough for this sample!\nPlease reduce the sample depth!");
            break;
        case SigSession::Pkt_data_err:
            title = L_S(STR_PAGE_MSG, S_ID(IDS_MSG_PACKET_ERROR), "Packet Error");
            details = L_S(STR_PAGE_MSG, S_ID(IDS_MSG_PACKET_ERROR_DET), 
            "the content of received packet are not expected!");
            _session->refresh(0);
            break;
        case SigSession::Data_overflow:
            dsv_info("MainWindow::on_session_error(),Data_overflow, stop capture");
            _session->stop_capture();
            title = L_S(STR_PAGE_MSG, S_ID(IDS_MSG_DATA_OVERFLOW), "Data Overflow");
            details = L_S(STR_PAGE_MSG, S_ID(IDS_MSG_DATA_OVERFLOW_DET), 
                      "USB bandwidth cannot support the current sample rate!\nPlease reduce the sample rate!");
            break;
        default:
            title = L_S(STR_PAGE_MSG, S_ID(IDS_MSG_UNDEFINED_ERROR), "Undefined Error");
            details = L_S(STR_PAGE_MSG, S_ID(IDS_MSG_UNDEFINED_ERROR_DET), "Unexpected error!");
            break;
        }

        if (_control_server != NULL)
            _control_server->notify_session_error(title, details);

        pv::dialogs::DSMessageBox msg(this, title);
        msg.mBox()->setText(details);
        msg.mBox()->setStandardButtons(QMessageBox::Ok);
        msg.mBox()->setIcon(QMessageBox::Warning);
        connect(_session->device_event_object(), SIGNAL(device_updated()), &msg, SLOT(accept()));
        _msg = &msg;
        msg.exec();
        _msg = NULL;

        _session->clear_error();
    }

    void MainWindow::save_config()
    { 
        if (_device_agent->have_instance() == false)
        {
            dsv_info("There is no need to save the configuration");
            return;
        }

        AppConfig &app = AppConfig::Instance();        

        if (_device_agent->is_hardware()){
            QString sessionFile = gen_config_file_path(true);
            save_config_to_file(sessionFile);
        }

        // Dock sizes on the offscreen screen are not the user's layout.
        if (!control::ControlMode::IsHeadless()){
            app.frameOptions.windowState = saveState(DOCK_LAYOUT_VERSION);
            app.SaveFrame();
        }
    }

    QString MainWindow::gen_config_file_path(bool isNewFormat)
    { 
        AppConfig &app = AppConfig::Instance();

        QString file = GetProfileDir();
        QDir dir(file);
        if (dir.exists() == false){
            dir.mkpath(file);
        } 

        QString driver_name = _device_agent->driver_name();
        QString mode_name = QString::number(_device_agent->get_work_mode()); 
        QString lang_name;
        QString base_path = dir.absolutePath() + "/" + driver_name + mode_name;

        if (!isNewFormat){
            lang_name = QString::number(app.frameOptions.language);           
        }

        return base_path + ".ses" + lang_name + ".dsc";
    }

    bool MainWindow::able_to_close()
    {
        if (_device_agent->is_hardware() && _session->have_hardware_data() == false){
            _sampling_bar->commit_settings();
        }
        // not used, refer to closeEvent of mainFrame
        save_config();
        
        if (confirm_to_store_data()){
            on_save();
            return false; 
        } 
        return true;
    }

    void MainWindow::on_protocol(bool visible)
    {
        _protocol_dock->setVisible(visible);

        if (visible && !_restoring_dock_layout)
            _protocol_dock->raise();

        if (!visible)
            _view->setFocus();
    }

    void MainWindow::on_trigger(bool visible)
    {
        if (_device_agent->get_work_mode() != DSO)
        {
            _trigger_widget->update_view();
            _trigger_dock->setVisible(visible);
            _dso_trigger_dock->setVisible(false);

            if (visible && !_restoring_dock_layout)
                _trigger_dock->raise();
        }
        else
        {
            _dso_trigger_widget->update_view();
            _trigger_dock->setVisible(false);
            _dso_trigger_dock->setVisible(visible);

            if (visible && !_restoring_dock_layout)
                _dso_trigger_dock->raise();
        }

        if (!visible)
            _view->setFocus();
    }

    void MainWindow::on_measure(bool visible)
    {
        _measure_dock->setVisible(visible);

        if (visible && !_restoring_dock_layout)
            _measure_dock->raise();

        if (!visible)
            _view->setFocus();
    }

    void MainWindow::on_search(bool visible)
    {
        _search_dock->setVisible(visible);
        _view->show_search_cursor(visible);

        if (!visible)
            _view->setFocus();
    }

    void MainWindow::on_screenShot()
    {
        AppConfig &app = AppConfig::Instance();
        QString dateTimeString = Formatting::DateTimeToString(QDateTime::currentDateTime(), TimeStrigFormatType::TIME_STR_FORMAT_SHORT2);
        QString default_name = app.userHistory.screenShotPath + "/" + APP_NAME + "-" + dateTimeString;

        int x = parentWidget()->pos().x();
        int y = parentWidget()->pos().y();
        int w = parentWidget()->frameGeometry().width();
        int h = parentWidget()->frameGeometry().height();

        (void)h;
        (void)w;
        (void)x;
        (void)y;

#ifdef _WIN32
    #if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        QPixmap pixmap = parentWidget()->grab();
    #else
        QPixmap pixmap = QPixmap::grabWidget(parentWidget());
    #endif
#elif __APPLE__ 
        x += MainFrame::Margin;
        y += MainFrame::Margin;
        w -= MainFrame::Margin * 2;
        h -= MainFrame::Margin * 2;

    #if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        QPixmap pixmap = QGuiApplication::primaryScreen()->grabWindow(winId(), x, y, w, h);
    #else
        QDesktopWidget *desktop = QApplication::desktop();
        int curMonitor = desktop->screenNumber(this);
        QPixmap pixmap = QGuiApplication::screens().at(curMonitor)->grabWindow(winId(), x, y, w, h);
    #endif       
#else       
        QPixmap pixmap = QGuiApplication::primaryScreen()->grabWindow(winId());
#endif

        QString format = "png";
        QString fileName = QFileDialog::getSaveFileName(
            this,
            L_S(STR_PAGE_DLG, S_ID(IDS_DLG_SAVE_AS), "Save As"),
            default_name,
            "png file(*.png);;jpeg file(*.jpeg)",
            &format);

        if (!fileName.isEmpty())
        {
            QStringList list = format.split('.').last().split(')');
            QString suffix = list.first();

            QFileInfo f(fileName);
            if (f.suffix().compare(suffix))
            {
                //tr
                fileName += "." + suffix;
            }

            pixmap.save(fileName, suffix.toLatin1());

            fileName = path::GetDirectoryName(fileName);

            if (app.userHistory.screenShotPath != fileName)
            {
                app.userHistory.screenShotPath = fileName;
                app.SaveHistory();
            }
        }
    }

    // save file
    void MainWindow::on_save()
    {
        using pv::dialogs::StoreProgress;

        if (_device_agent->have_instance() == false)
        {
            dsv_info("Have no device, can't to save data.");
            return;
        }

        if (_session->is_working()){
            dsv_info("Save data: stop the current device."); 
            _session->stop_capture();
        }

        _session->set_saving(true);

        StoreProgress *dlg = new StoreProgress(_session, this);
        dlg->SetView(_view);
        dlg->save_run(this);
    }

    void MainWindow::on_export()
    {
        using pv::dialogs::StoreProgress;

        if (_session->is_working()){
            dsv_info("Export data: stop the current device."); 
            _session->stop_capture();
        }

        StoreProgress *dlg = new StoreProgress(_session, this);
        dlg->SetView(_view);
        dlg->export_run();
    }

    bool MainWindow::on_load_session(QString name)
    {
        return load_config_from_file(name);
    }

    bool MainWindow::load_config_from_file(QString file)
    {
        if (file == ""){
            dsv_err("File name is empty.");
            assert(false);
        }

        _protocol_widget->del_all_protocol();

        std::string file_name = pv::path::ToUnicodePath(file);
        dsv_info("Load device profile: \"%s\"", file_name.c_str());
        
        QFile sf(file);

        if (!sf.exists()){ 
            dsv_warn("Warning: device profile is not exists: \"%s\"", file_name.c_str());
            return false;
        }

        if (!sf.open(QIODevice::ReadOnly))
        {
            dsv_warn("Warning: Couldn't open device profile to load!");
            return false;
        }

        QString data = QString::fromUtf8(sf.readAll());
        QJsonDocument doc = QJsonDocument::fromJson(data.toUtf8());
        sf.close();

        bool bDecoder = false;
        int ret = load_config_from_json(doc, bDecoder);

        if (ret && _device_agent->get_work_mode() == DSO)
        {
            _dso_trigger_widget->update_view();
        }

        if (_device_agent->is_hardware()){
            _title_ext_string = file;
            update_title_bar_text();
        }

        return ret;
    }

    bool MainWindow::gen_config_json(QJsonObject &sessionVar)
    {
        AppConfig &app = AppConfig::Instance();

        GVariant *gvar_opts;
        GVariant *gvar;
        gsize num_opts;

        QString title = QApplication::applicationName() + " v" + QApplication::applicationVersion();

        QJsonArray channelVar;
        sessionVar["Version"] = QJsonValue::fromVariant(SESSION_FORMAT_VERSION);
        sessionVar["Device"] = QJsonValue::fromVariant(_device_agent->driver_name());
        sessionVar["DeviceMode"] = QJsonValue::fromVariant(_device_agent->get_work_mode());
        sessionVar["Language"] = QJsonValue::fromVariant(app.frameOptions.language);
        sessionVar["Title"] = QJsonValue::fromVariant(title);

        if (_device_agent->is_hardware() && _device_agent->get_work_mode() == LOGIC)
        {
            sessionVar["CollectMode"] = _session->get_collect_mode();
        }

        if (_device_agent->is_hardware() && _device_agent->get_work_mode() == LOGIC)
        {
            QJsonObject stackingObj;
            const LogicStackingConfig &stacking = _session->logic_stacking_config();
            stackingObj["enabled"] = stacking.enabled;
            stackingObj["master_handle"] = QString::number((qulonglong)stacking.master_handle);
            stackingObj["show_sync_channel"] = stacking.show_sync_channel;
            stackingObj["reference_alignment_enabled"] = stacking.reference_alignment_enabled;
            stackingObj["drift_correction_enabled"] = stacking.drift_correction_enabled;
            stackingObj["drift_master_channel"] = stacking.master_reference_channel;
            stackingObj["reference_edge_mode"] = stacking.reference_edge_mode;
            stackingObj["channel_count"] = stacking.channel_count;
            stackingObj["master_channels"] = LogicStackingConfig::channels_to_string(stacking.master_channels);

            ds_device_base_info *devices = NULL;
            int device_count = 0;
            if (ds_get_device_list(&devices, &device_count) != SR_OK)
                devices = NULL;

            save_stacking_identity(devices, device_count, stacking, 0,
                                   stackingObj, "master_name", "master_unique_id");

            QJsonArray secondariesArray;
            for (size_t i = 0; i < stacking.secondaries.size(); i++){
                const LogicStackingSecondary &secondary = stacking.secondaries[i];
                QJsonObject secondaryObj;
                secondaryObj["handle"] = QString::number((qulonglong)secondary.handle);
                secondaryObj["sync_channel"] = secondary.sync_channel;
                secondaryObj["manual_shift_ps"] = QString::number((qlonglong)secondary.manual_shift_ps);
                secondaryObj["reference_channel"] = secondary.reference_channel;
                secondaryObj["threshold"] = secondary.threshold;
                secondaryObj["filter"] = secondary.filter;
                secondaryObj["channels"] = LogicStackingConfig::channels_to_string(secondary.channels);
                save_stacking_identity(devices, device_count, stacking, (int)i + 1,
                                       secondaryObj, "name", "unique_id");
                secondariesArray.append(secondaryObj);
            }
            stackingObj["secondaries"] = secondariesArray;

            // Builds without multi-analyzer stacking read one secondary from these keys
            if (!stacking.secondaries.empty()){
                const LogicStackingSecondary &secondary = stacking.secondaries.front();
                stackingObj["secondary_handle"] = QString::number((qulonglong)secondary.handle);
                stackingObj["secondary_sync_channel"] = secondary.sync_channel;
                stackingObj["secondary_manual_shift_ps"] = QString::number((qlonglong)secondary.manual_shift_ps);
                stackingObj["drift_secondary_channel"] = secondary.reference_channel;
                save_stacking_identity(devices, device_count, stacking, 1,
                                       stackingObj, "secondary_name", "secondary_unique_id");
            }

            if (devices != NULL)
                g_free(devices);

            sessionVar["LogicStacking"] = stackingObj;
        }

        gvar_opts = _device_agent->get_config_list(NULL, SR_CONF_DEVICE_SESSIONS);
        if (gvar_opts == NULL)
        {
            dsv_warn("Device config list is empty. id:SR_CONF_DEVICE_SESSIONS");
            /* Driver supports no device instance sessions. */
            return false;
        }

        const int *const options = (const int32_t *)g_variant_get_fixed_array(
                                        gvar_opts, &num_opts, sizeof(int32_t));

        for (unsigned int i = 0; i < num_opts; i++)
        {
            const struct sr_config_info *const info = _device_agent->get_config_info(options[i]);
            gvar = _device_agent->get_config(info->key);
            if (gvar != NULL)
            {
                if (info->datatype == SR_T_BOOL)
                    sessionVar[info->name] = QJsonValue::fromVariant(g_variant_get_boolean(gvar));
                else if (info->datatype == SR_T_UINT64)
                    sessionVar[info->name] = QJsonValue::fromVariant(QString::number(g_variant_get_uint64(gvar)));
                else if (info->datatype == SR_T_UINT8)
                    sessionVar[info->name] = QJsonValue::fromVariant(g_variant_get_byte(gvar));
                 else if (info->datatype == SR_T_INT16)
                    sessionVar[info->name] = QJsonValue::fromVariant(g_variant_get_int16(gvar));
                else if (info->datatype == SR_T_FLOAT) //save as string format
                    sessionVar[info->name] = QJsonValue::fromVariant(QString::number(g_variant_get_double(gvar)));
                else if (info->datatype == SR_T_CHAR)
                    sessionVar[info->name] = QJsonValue::fromVariant(g_variant_get_string(gvar, NULL));
                else if (info->datatype == SR_T_LIST)
                    sessionVar[info->name] =  QJsonValue::fromVariant(g_variant_get_int16(gvar));
                else{
                    dsv_err("Unkown config info type:%d", info->datatype);
                    assert(false);
                }
                g_variant_unref(gvar);                
            }
        }

        for (auto s : _session->get_signals())
        {
            QJsonObject s_obj;
            s_obj["index"] = s->get_index();
            s_obj["view_index"] = s->get_view_index();
            s_obj["type"] = s->get_type();
            s_obj["enabled"] = s->enabled();
            s_obj["name"] = s->get_name();

            if (s->get_colour().isValid())
                s_obj["colour"] = QJsonValue::fromVariant(s->get_colour());
            else
                s_obj["colour"] = QJsonValue::fromVariant("default");

            view::LogicSignal *logicSig = NULL;
            if ((logicSig = dynamic_cast<view::LogicSignal *>(s)))
            {
                s_obj["strigger"] = logicSig->get_trig();
            }
            
            if (s->signal_type() == SR_CHANNEL_DSO)
            {
                view::DsoSignal *dsoSig = (view::DsoSignal*)s;
                s_obj["vdiv"] = QJsonValue::fromVariant(static_cast<qulonglong>(dsoSig->get_vDialValue()));
                s_obj["vfactor"] = QJsonValue::fromVariant(static_cast<qulonglong>(dsoSig->get_factor()));
                s_obj["coupling"] = dsoSig->get_acCoupling();
                s_obj["trigValue"] = dsoSig->get_trig_vrate();
                s_obj["zeroPos"] = dsoSig->get_zero_ratio();
            }
 
            if (s->signal_type() == SR_CHANNEL_ANALOG)
            {
                view::AnalogSignal *analogSig = (view::AnalogSignal*)s;
                s_obj["vdiv"] = QJsonValue::fromVariant(static_cast<qulonglong>(analogSig->get_vdiv()));
                s_obj["vfactor"] = QJsonValue::fromVariant(static_cast<qulonglong>(analogSig->get_factor()));
                s_obj["coupling"] = analogSig->get_acCoupling();
                s_obj["zeroPos"] = analogSig->get_zero_ratio();
                s_obj["mapUnit"] = analogSig->get_mapUnit();
                s_obj["mapMin"] = analogSig->get_mapMin();
                s_obj["mapMax"] = analogSig->get_mapMax();
                s_obj["mapDefault"] = analogSig->get_mapDefault();
            }
            channelVar.append(s_obj);
        }
        sessionVar["channel"] = channelVar;

        if (_device_agent->get_work_mode() == LOGIC)
        {
            sessionVar["trigger"] = _trigger_widget->get_session();
            sessionVar["search"] = _search_widget->get_session();
        }

        StoreSession ss(_session);
        QJsonArray decodeJson;
        ss.gen_decoders_json(decodeJson);
        sessionVar["decoder"] = decodeJson;

        if (_device_agent->get_work_mode() == DSO)
        {
            sessionVar["measure"] = _view->get_viewstatus()->get_session();
        }

        if (gvar_opts != NULL)
            g_variant_unref(gvar_opts);

        return true;
    }

    bool MainWindow::load_config_from_json(QJsonDocument &doc, bool &haveDecoder)
    {
        haveDecoder = false;

        QJsonObject sessionObj = doc.object();

        int mode = _device_agent->get_work_mode();

        // check config file version
        if (!sessionObj.contains("Version"))
        {
            dsv_dbg("Profile version is not exists!");
            return false;
        }

        int format_ver = sessionObj["Version"].toInt();

        if (format_ver < 2)
        {
            dsv_err("Profile version is error!");
            return false;
        }

        if (sessionObj.contains("CollectMode") && _device_agent->is_hardware()){
            int collect_mode = sessionObj["CollectMode"].toInt();
            _session->set_collect_mode((DEVICE_COLLECT_MODE)collect_mode);
        }

        int conf_dev_mode = sessionObj["DeviceMode"].toInt();

        if (_device_agent->is_hardware())
        {
            QString driverName = _device_agent->driver_name();
            QString sessionDevice = sessionObj["Device"].toString();            
            // check device and mode
            if (driverName != sessionDevice || mode != conf_dev_mode)
            {
                MsgBox::Show(NULL, L_S(STR_PAGE_MSG, S_ID(IDS_MSG_PROFILE_NOT_COMPATIBLE), "Profile is not compatible with current device or mode!"), this);
                return false;
            }
        }

        if (_device_agent->is_hardware())
        {
            LogicStackingConfig stacking;
            bool stacking_remap_required = false;
            if (conf_dev_mode == LOGIC && sessionObj.contains("LogicStacking"))
            {
                QJsonObject stackingObj = sessionObj["LogicStacking"].toObject();
                stacking.enabled = stackingObj["enabled"].toBool();
                stacking.master_handle = (ds_device_handle)stackingObj["master_handle"].toString().toULongLong();
                stacking.master_reference_channel = stackingObj["drift_master_channel"].toInt();
                stacking.show_sync_channel = stackingObj["show_sync_channel"].toBool();
                stacking.reference_alignment_enabled = stackingObj["reference_alignment_enabled"].toBool();
                stacking.drift_correction_enabled = stackingObj["drift_correction_enabled"].toBool();
                stacking.reference_edge_mode = stackingObj.contains("reference_edge_mode") ?
                    stackingObj["reference_edge_mode"].toInt(LogicStackingReferenceRising) :
                    LogicStackingReferenceRising;
                if (!LogicStackingConfig::reference_edge_mode_valid(stacking.reference_edge_mode))
                    stacking.reference_edge_mode = LogicStackingReferenceRising;
                // Sessions from before channel selection capture all 32 channels
                stacking.channel_count = stackingObj["channel_count"].toInt(LogicStackingChannelsPerAnalyzer);
                stacking.master_channels = LogicStackingConfig::channels_from_string(
                    stackingObj["master_channels"].toString());

                std::vector<SavedStackingAnalyzer> saved(1);
                saved[0].handle = stacking.master_handle;
                saved[0].name = stackingObj["master_name"].toString();
                saved[0].unique_id = stackingObj["master_unique_id"].toString();
                stacking.master_name = saved[0].name;
                stacking.master_unique_id = saved[0].unique_id;

                if (stackingObj["secondaries"].isArray()){
                    const QJsonArray secondariesArray = stackingObj["secondaries"].toArray();
                    for (const QJsonValue &value : secondariesArray){
                        if (stacking.analyzer_count() >= LogicStackingMaxAnalyzers)
                            break;

                        const QJsonObject secondaryObj = value.toObject();
                        LogicStackingSecondary secondary;
                        secondary.handle = (ds_device_handle)secondaryObj["handle"].toString().toULongLong();
                        secondary.sync_channel = secondaryObj["sync_channel"].toInt();
                        secondary.manual_shift_ps = secondaryObj["manual_shift_ps"].toString().toLongLong();
                        secondary.reference_channel = secondaryObj["reference_channel"].toInt();
                        // Negative or missing: the master's threshold and filter
                        secondary.threshold = secondaryObj["threshold"].toDouble(-1.0);
                        secondary.filter = secondaryObj["filter"].toInt(-1);
                        secondary.channels = LogicStackingConfig::channels_from_string(
                            secondaryObj["channels"].toString());
                        secondary.name = secondaryObj["name"].toString();
                        secondary.unique_id = secondaryObj["unique_id"].toString();
                        stacking.secondaries.push_back(secondary);

                        SavedStackingAnalyzer analyzer;
                        analyzer.handle = secondary.handle;
                        analyzer.name = secondary.name;
                        analyzer.unique_id = secondary.unique_id;
                        saved.push_back(analyzer);
                    }
                }
                else if (stackingObj.contains("secondary_handle")){
                    // Sessions saved before multi-analyzer stacking have one secondary
                    LogicStackingSecondary secondary;
                    secondary.handle = (ds_device_handle)stackingObj["secondary_handle"].toString().toULongLong();
                    secondary.sync_channel = stackingObj["secondary_sync_channel"].toInt();
                    secondary.manual_shift_ps = stackingObj["secondary_manual_shift_ps"].toString().toLongLong();
                    secondary.reference_channel = stackingObj["drift_secondary_channel"].toInt();
                    secondary.name = stackingObj["secondary_name"].toString();
                    secondary.unique_id = stackingObj["secondary_unique_id"].toString();
                    stacking.secondaries.push_back(secondary);

                    SavedStackingAnalyzer analyzer;
                    analyzer.handle = secondary.handle;
                    analyzer.name = secondary.name;
                    analyzer.unique_id = secondary.unique_id;
                    saved.push_back(analyzer);
                }

                if (stacking.enabled && !stacking.has_channel_model()){
                    dsv_warn("Ignoring an invalid logic stacking setup in the session.");
                    stacking.enabled = false;
                }

                if (stacking.enabled){
                    const std::vector<ds_device_handle> matched = match_stacking_analyzers(saved);
                    stacking.master_handle = matched[0];
                    for (size_t i = 0; i < stacking.secondaries.size(); i++)
                        stacking.secondaries[i].handle = matched[i + 1];

                    // Keep the virtual stacking setup alive so channel names/decoders can restore.
                    stacking_remap_required = !stacking.is_valid();
                }
            }

            if (!_session->set_logic_stacking_config(stacking))
                return false;

            if (stacking_remap_required){
                delay_prop_msg(L_S(STR_PAGE_MSG,
                                   S_ID(IDS_MSG_STACKING_REMAP_REQUIRED_LOAD),
                                   "The analyzers saved in this stacking session were not found. Open Stacking settings and remap the master and secondary devices to use the saved setup."));
            }
        }

        // load device settings
        GVariant *gvar_opts = _device_agent->get_config_list(NULL, SR_CONF_DEVICE_SESSIONS);
        gsize num_opts;

        if (gvar_opts != NULL)
        {
            const int *const options = (const int32_t *)g_variant_get_fixed_array(
                gvar_opts, &num_opts, sizeof(int32_t));

            for (unsigned int i = 0; i < num_opts; i++)
            {
                const struct sr_config_info *info = _device_agent->get_config_info(options[i]);

                if (!sessionObj.contains(info->name))
                    continue;

                GVariant *gvar = NULL;
                int id = 0;

                if (info->datatype == SR_T_BOOL){
                    gvar = g_variant_new_boolean(sessionObj[info->name].toInt());
                }
                else if (info->datatype == SR_T_UINT64){
                    //from string text.
                    gvar = g_variant_new_uint64(sessionObj[info->name].toString().toULongLong());         
                }
                else if (info->datatype == SR_T_UINT8){
                    if (sessionObj[info->name].toString() != "")
                        gvar = g_variant_new_byte(sessionObj[info->name].toString().toUInt());
                    else
                        gvar = g_variant_new_byte(sessionObj[info->name].toInt());                       
                }
                else if (info->datatype == SR_T_INT16){
                    gvar = g_variant_new_int16(sessionObj[info->name].toInt());
                }
                else if (info->datatype == SR_T_FLOAT){
                    if (sessionObj[info->name].toString() != "")
                        gvar = g_variant_new_double(sessionObj[info->name].toString().toDouble());
                    else
                        gvar = g_variant_new_double(sessionObj[info->name].toDouble()); 
                }
                else if (info->datatype == SR_T_CHAR){
                    gvar = g_variant_new_string(sessionObj[info->name].toString().toLocal8Bit().data());
                }
                else if (info->datatype == SR_T_LIST)
                { 
                    id = 0;

                    if (format_ver > 2){
                        // Is new version format.
                        id = sessionObj[info->name].toInt();
                    }
                    else{
                        const char *fd_key = sessionObj[info->name].toString().toLocal8Bit().data();
                        id = ds_dsl_option_value_to_code(conf_dev_mode, info->key, fd_key);
                        if (id == -1){
                            dsv_err("Convert failed, key:\"%s\", value:\"%s\""
                                ,info->name, fd_key);
                            id = 0; //set default value.
                        }
                        else{
                            dsv_info("Convert success, key:\"%s\", value:\"%s\", get code:%d"
                                ,info->name, fd_key, id);
                        }
                    }            
                    gvar = g_variant_new_int16(id);
                }

                if (gvar == NULL)
                {
                    dsv_warn("Warning: Profile failed to parse key:'%s'", info->name);
                    continue;
                }

                bool bFlag = _device_agent->set_config(info->key, gvar);
                if (!bFlag){
                    dsv_err("Set device config option failed, id:%d, code:%d", info->key, id);
                }   
            }
        }

        // Restoring the master's operation and channel mode enabled all its
        // channels again; the stacking setup decides both
        _device_agent->apply_logic_stacking_master();

        // load channel settings
        if (mode == DSO)
        {
            for (const GSList *l = _device_agent->get_channels(); l; l = l->next)
            {
                sr_channel *const probe = (sr_channel *)l->data;
                assert(probe);

                for (const QJsonValue &value : sessionObj["channel"].toArray())
                {
                    QJsonObject obj = value.toObject();
                    if (QString(probe->name) == obj["name"].toString() &&
                        probe->type == obj["type"].toDouble())
                    {
                        load_probe_analog_settings(probe, obj);
                        probe->enabled = obj["enabled"].toBool();
                        break;
                    }
                }
            }
        }
        else
        {
            // Stacked channels exist exactly while their inputs are selected, and
            // the merger writes data for every one, so they must stay enabled
            const bool stacking = _device_agent->is_logic_stacking();

            for (const GSList *l = _device_agent->get_channels(); l; l = l->next)
            {
                sr_channel *const probe = (sr_channel *)l->data;
                assert(probe);
                bool isEnabled = false;

                for (const QJsonValue &value : sessionObj["channel"].toArray())
                {
                    QJsonObject obj = value.toObject();

                    if ((probe->index == obj["index"].toInt()) &&
                        (probe->type == obj["type"].toInt()))
                    {
                        isEnabled = true;
                        QString chan_name = obj["name"].toString().trimmed();
                        if (chan_name == ""){
                            chan_name = QString::number(probe->index);
                        }
                        
                        if (!stacking)
                            probe->enabled = obj["enabled"].toBool();
                        probe->name = g_strdup(chan_name.toStdString().c_str());
                        load_probe_analog_settings(probe, obj);

                        if (obj.contains("mapDefault"))
                        {
                            probe->map_default = obj["mapDefault"].toBool();
                        }

                        break;
                    }
                }
                if (!isEnabled && !stacking)
                    probe->enabled = false;
            }
        }

        _session->reload();

        // load signal setting
        if (mode == DSO)
        {
            for (auto s : _session->get_signals())
            {
                for (const QJsonValue &value : sessionObj["channel"].toArray())
                {
                    QJsonObject obj = value.toObject();

                    if (s->get_name() ==  obj["name"].toString() &&
                        s->get_type() ==  obj["type"].toDouble())
                    {
                        s->set_colour(QColor(obj["colour"].toString()));
                       
                        if (s->signal_type() == SR_CHANNEL_DSO)
                        {   
                            view::DsoSignal *dsoSig = (view::DsoSignal*)s;
                            dsoSig->load_settings();
                            dsoSig->set_zero_ratio(obj["zeroPos"].toDouble());
                            dsoSig->set_trig_ratio(obj["trigValue"].toDouble());
                            dsoSig->commit_settings();
                        }
                        break;
                    }
                }
            }
        }
        else
        {
            for (auto s : _session->get_signals())
            {
                for (const QJsonValue &value : sessionObj["channel"].toArray())
                {
                    QJsonObject obj = value.toObject();
                    if ((s->get_index() == obj["index"].toInt()) &&
                        (s->get_type() == obj["type"].toInt()))
                    {
                        QString chan_name = obj["name"].toString().trimmed();
                        if (chan_name == ""){
                            chan_name = QString::number(s->get_index());
                        }

                        s->set_colour(QColor(obj["colour"].toString()));
                        s->set_name(chan_name);

                        view::LogicSignal *logicSig = NULL;
                        if ((logicSig = dynamic_cast<view::LogicSignal *>(s)))
                        {
                            logicSig->set_trig(obj["strigger"].toDouble());
                        }
 
                        if (s->signal_type() == SR_CHANNEL_DSO)
                        {
                            view::DsoSignal *dsoSig = (view::DsoSignal*)s;
                            dsoSig->load_settings();
                            dsoSig->set_zero_ratio(obj["zeroPos"].toDouble());
                            dsoSig->set_trig_ratio(obj["trigValue"].toDouble());
                            dsoSig->commit_settings();
                        }
 
                        if (s->signal_type() == SR_CHANNEL_ANALOG)
                        {   
                            view::AnalogSignal *analogSig = (view::AnalogSignal*)s;
                            analogSig->set_zero_ratio(obj["zeroPos"].toDouble());
                            analogSig->commit_settings();
                        }
                        
                        break;
                    }
                }
            }
        }

        // update UI settings
        _sampling_bar->update_sample_rate_list();
        _sampling_bar->reload();
        _trigger_widget->device_updated();
        _view->header_updated();

        // load trigger settings
        if (sessionObj.contains("trigger"))
        {
            _trigger_widget->set_session(sessionObj["trigger"].toObject());
        }

        if (sessionObj.contains("search"))
        {
            _search_widget->set_session(sessionObj["search"].toObject());
        }

        // load decoders
        if (sessionObj.contains("decoder"))
        {
            QJsonArray deArray = sessionObj["decoder"].toArray();
            if (deArray.empty() == false)
            {
                haveDecoder = true;
                StoreSession ss(_session);
                ss.load_decoders(_protocol_widget, deArray);
                _view->update_all_trace_postion();
            }
        }

        // load measure
        if (sessionObj.contains("measure"))
        {
            auto *bottom_bar = _view->get_viewstatus();
            bottom_bar->load_session(sessionObj["measure"].toArray(), format_ver);
        }

        if (gvar_opts != NULL)
            g_variant_unref(gvar_opts);

        load_channel_view_indexs(doc);

        return true;
    }

    void MainWindow::load_channel_view_indexs(QJsonDocument &doc)
    {
        QJsonObject sessionObj = doc.object();

        int mode = _device_agent->get_work_mode();
        if (mode != LOGIC)
            return;

        std::vector<int> view_indexs;

        for (const QJsonValue &value : sessionObj["channel"].toArray()){
            QJsonObject obj = value.toObject();

            if (obj.contains("view_index")){  
                view_indexs.push_back(obj["view_index"].toInt());
            }
        }

         if (view_indexs.size()){
            int i = 0;

            for (auto s : _session->get_signals()){
                s->set_view_index(view_indexs[i]);
                i++;
            }

            _view->update_all_trace_postion();
        }
    }
    
    bool MainWindow::on_store_session(QString name)
    {
        return save_config_to_file(name);
    }

    // Like on_load_file, but tells the control client whether it worked.
    bool MainWindow::control_open_file(const QString &path)
    {
        if (_device_agent->is_hardware()){
            save_config();
        }

        try
        {
            if (_session->set_file(path))
                return true;
        }
        catch (QString e)
        {
            dsv_err("Failed to load file: %s", e.toUtf8().data());
        }

        if (!_device_agent->have_instance()){
            _session->set_default_device();
        }
        return false;
    }

    bool MainWindow::control_load_config(const QString &path)
    {
        return load_config_from_file(path);
    }

    bool MainWindow::control_store_config(const QString &path)
    {
        return save_config_to_file(path);
    }

    QString MainWindow::control_default_config()
    {
        return _file_bar->genDefaultSessionFile();
    }

    ISessionDataGetter *MainWindow::control_session_data()
    {
        return this;
    }

    void MainWindow::control_quit()
    {
        // The client decides what to save: no "Save captured data?". The rest
        // is the normal exit path, which saves the device profile and releases
        // the device.
        _control_quitting = true;

        QWidget *top = AppControl::Instance()->GetTopWindow();
        if (top != NULL)
            top->close();
        else
            QCoreApplication::quit();
    }

    bool MainWindow::save_config_to_file(QString name)
    {
        if (name == ""){
            dsv_err("Session file name is empty.");
            assert(false);
        }

        std::string file_name = pv::path::ToUnicodePath(name);
        dsv_info("Store session to file: \"%s\"", file_name.c_str());

        QFile sf(name);
        if (!sf.open(QIODevice::WriteOnly | QIODevice::Text))
        {
            dsv_warn("Warning: Couldn't open profile to write!");
            return false;
        }

        QTextStream outStream(&sf);
        encoding::set_utf8(outStream);

        QJsonObject sessionVar;
        if (!gen_config_json(sessionVar)){
            return false;
        }

        QJsonDocument sessionDoc(sessionVar);
        outStream << QString::fromUtf8(sessionDoc.toJson());
        sf.close();
        return true;
    }

    bool MainWindow::genSessionData(std::string &str)
    {
        QJsonObject sessionVar;
        if (!gen_config_json(sessionVar))
        {
            return false;
        }

        QJsonDocument sessionDoc(sessionVar);
        QString data = QString::fromUtf8(sessionDoc.toJson());
        str.append(data.toLocal8Bit().data());
        return true;
    }

    void MainWindow::set_dock_tab_font(QTabBar *bar)
    {
        // Same size as the dock titles (see the docks' UpdateFont()).
        QFont font = this->font();
        font.setPointSizeF(AppConfig::Instance().appOptions.fontSize + 1);
        bar->setFont(font);
    }

    void MainWindow::update_dock_tab_font()
    {
        // The tab bars of tabified docks belong to QMainWindow, not to a dock,
        // so no dock's UpdateFont() reaches them.
        for (auto bar : findChildren<QTabBar*>(QString(), Qt::FindDirectChildrenOnly))
            set_dock_tab_font(bar);
    }

    bool MainWindow::event(QEvent *event)
    {
        // QMainWindow creates dock tab bars lazily and recreates them on
        // restoreState(), so style each one as it appears.
        if (event->type() == QEvent::ChildPolished)
        {
            QTabBar *bar = qobject_cast<QTabBar*>(static_cast<QChildEvent*>(event)->child());
            if (bar != NULL)
                set_dock_tab_font(bar);
        }

        return QMainWindow::event(event);
    }

    void MainWindow::restore_dock()
    { 
        // default dockwidget size
        AppConfig &app = AppConfig::Instance();
        QByteArray st = app.frameOptions.windowState;
        if (!st.isEmpty())
        {
            try
            {
                // Versioned so a windowState saved before the right-side docks
                // were tabified doesn't restore the old split (scrolling) layout.
                restoreState(st, DOCK_LAYOUT_VERSION);
            }
            catch (...)
            {
                MsgBox::Show(NULL, L_S(STR_PAGE_MSG, S_ID(IDS_MSG_RESTORE_WINDOW_ERROR), "restore window status error!"));
            }
        }

        // Resotre the dock pannel.
        if (_device_agent->have_instance()){
            _restoring_dock_layout = true;
            _trig_bar->reload();
            _restoring_dock_layout = false;
        }
    }

    bool MainWindow::eventFilter(QObject *object, QEvent *event)
    {
        (void)object;
    
        if (event->type() == QEvent::KeyPress)
        {
            const auto &sigs = _session->get_signals();
            QKeyEvent *ke = (QKeyEvent *)event;
            
            int modifier = ke->modifiers(); 
            // [ and ] need AltGr on many keyboards, which can come with
            // Ctrl and Alt (Windows), so they don't count as shortcuts.
            const bool bracket = ke->key() == Qt::Key_BracketLeft
                              || ke->key() == Qt::Key_BracketRight;
 
            if(!bracket &&
               (modifier & Qt::ControlModifier || 
               modifier & Qt::ShiftModifier || 
               modifier & Qt::AltModifier))
            {
                return true;
            }

            high_resolution_clock::time_point key_press_time = high_resolution_clock::now();
            milliseconds timeInterval = std::chrono::duration_cast<milliseconds>(key_press_time - _last_key_press_time);
            int64_t time_keep =  timeInterval.count();
            if (time_keep < 200){
                return true;
            }
            _last_key_press_time = key_press_time;           
            
            switch (ke->key())
            {
            case Qt::Key_S:
                _sampling_bar->run_or_stop();
                break;

            case Qt::Key_I:
                _sampling_bar->run_or_stop_instant();
                break;

            case Qt::Key_T:
                _trig_bar->trigger_clicked();
                break;

            case Qt::Key_D:
                _trig_bar->protocol_clicked();
                break;

            case Qt::Key_M:
                _trig_bar->measure_clicked();
                break;

            case Qt::Key_R:
                _trig_bar->search_clicked();
                break;

            case Qt::Key_O:
                _sampling_bar->config_device();
                break;

            case Qt::Key_PageUp:
#ifdef _WIN32
            case 33:
#endif
                _view->set_scale_offset(_view->scale(),
                                        _view->x_offset() - _view->get_view_width());
                break;
            case Qt::Key_PageDown:
#ifdef _WIN32
            case 34:
#endif
                _view->set_scale_offset(_view->scale(),
                                        _view->x_offset() + _view->get_view_width());

                break;

            case Qt::Key_Left:
#ifdef _WIN32
            case 37:
#endif
                _view->zoom(1);
                break;

            case Qt::Key_Right:
#ifdef _WIN32
            case 39:
#endif
                _view->zoom(-1);
                break;

            // Zoom in and out, as in GTKWave and image editors.
            case Qt::Key_BracketRight:
                _view->zoom(1);
                break;

            case Qt::Key_BracketLeft:
                _view->zoom(-1);
                break;

            // The whole capture, as a right double-click in the view does.
            case Qt::Key_F:
                if (_device_agent->get_work_mode() == LOGIC && _view->get_view_width() > 0)
                    _view->set_scale_offset(_view->get_maxscale(), _view->get_min_offset());
                break;

            case Qt::Key_0:
                for (auto s : sigs)
                {
                    if (s->signal_type() == SR_CHANNEL_DSO)
                    {
                        view::DsoSignal *dsoSig = (view::DsoSignal*)s;
                        if (dsoSig->get_index() == 0)
                            dsoSig->set_vDialActive(!dsoSig->get_vDialActive());
                        else
                            dsoSig->set_vDialActive(false);
                    }
                }
                _view->setFocus();
                update();
                break;

            case Qt::Key_1:
                for (auto s : sigs)
                {
                    if (s->signal_type() == SR_CHANNEL_DSO)
                    {
                        view::DsoSignal *dsoSig = (view::DsoSignal*)s;
                        if (dsoSig->get_index() == 1)
                            dsoSig->set_vDialActive(!dsoSig->get_vDialActive());
                        else
                            dsoSig->set_vDialActive(false);
                    }
                }
                _view->setFocus();
                update();
                break;

            case Qt::Key_Up: 
#ifdef _WIN32
            case 38:
#endif
                for (auto s : sigs)
                {
                    if (s->signal_type() == SR_CHANNEL_DSO){
                        view::DsoSignal *dsoSig = (view::DsoSignal*)s;
                        if (dsoSig->get_vDialActive())
                        {
                            dsoSig->go_vDialNext(true);
                            update();
                            break;
                        }
                    }
                }
                break;

            case Qt::Key_Down:
#ifdef _WIN32
            case 40:
#endif
                for (auto s : sigs)
                {
                    if (s->signal_type() == SR_CHANNEL_DSO){
                        view::DsoSignal *dsoSig = (view::DsoSignal*)s;
                        if (dsoSig->get_vDialActive())
                        {
                            dsoSig->go_vDialPre(true);
                            update();
                            break;
                        }
                    }
                }
                break;
           
            default:
                QWidget::keyPressEvent((QKeyEvent *)event);
            }
            return true;
        }
        return false;
    }

    void MainWindow::switchLanguage(int language)
    {
        if (language == 0)
            return;
        
        AppConfig &app = AppConfig::Instance();

        if (app.frameOptions.language != language && language > 0)
        {
            app.frameOptions.language = language;
            app.SaveFrame();
            LangResource::Instance()->Load(language);     
        }        

        if (language == LAN_CN)
        {
            (void)_qtTrans.load(":/qt_" + QString::number(language));
            qApp->installTranslator(&_qtTrans);
            (void)_myTrans.load(":/my_" + QString::number(language));
            qApp->installTranslator(&_myTrans);
        }
        else if (language == LAN_EN || language == LAN_DE)
        {
            qApp->removeTranslator(&_qtTrans);
            qApp->removeTranslator(&_myTrans);
        }

        retranslateUi();

        UiManager::Instance()->Update(UI_UPDATE_ACTION_LANG);
        _session->update_lang_text();
    }

    void MainWindow::switchTheme(QString style)
    {
        AppConfig &app = AppConfig::Instance();

        const bool systemChanged = app.IsSystemStyle() != (style == THEME_STYLE_SYSTEM);
        if (app.frameOptions.style != style)
        {
            app.frameOptions.style = style;
            app.SaveFrame();
        }

        app.ApplyTheme();
        apply_toolbar_icon_size();

        UiManager::Instance()->Update(UI_UPDATE_ACTION_THEME);
        UiManager::Instance()->Update(UI_UPDATE_ACTION_FONT);
        update_dock_tab_font();

        data_updated();
#if defined(Q_OS_LINUX) || defined(Q_OS_DARWIN)
        if (systemChanged){
            MsgBox::Show(L_S(STR_PAGE_MSG, S_ID(IDS_MSG_THEME_RESTART),
                "Restart DSView to apply the window decorations and transparency for this theme."));
        }
#else
        (void)systemChanged;
#endif
    }

    void MainWindow::data_updated()
    {
        _event.data_updated(); // safe call
    }

    void MainWindow::on_data_updated()
    {
        _measure_widget->reCalc();
        _view->data_updated();
    }

    void MainWindow::on_open_doc()
    {
        openDoc();
    }

    void MainWindow::openDoc()
    {
        QDir dir(GetAppDataDir());
        AppConfig &app = AppConfig::Instance();
        int lan = app.frameOptions.language;
        QDesktopServices::openUrl(
            QUrl("file:///" + dir.absolutePath() + "/ug" + QString::number(lan) + ".pdf"));
    }

    void MainWindow::update_capture()
    {
        _view->update_hori_res();
    }

    void MainWindow::cur_snap_samplerate_changed()
    {
        _event.cur_snap_samplerate_changed(); // safe call
    }

    void MainWindow::on_cur_snap_samplerate_changed()
    {
        _measure_widget->reCalc();
    }

    /*------------------on event end-------*/

    void MainWindow::signals_changed()
    {
        _event.signals_changed(); // safe call
    }

    void MainWindow::on_signals_changed()
    {
        _view->signals_changed(NULL);
        _trigger_widget->update_view();
    }

    void MainWindow::receive_trigger(quint64 trigger_pos)
    {
        _event.receive_trigger(trigger_pos); // save call
    }

    void MainWindow::on_receive_trigger(quint64 trigger_pos)
    {
        _view->receive_trigger(trigger_pos);
    }

    void MainWindow::frame_ended()
    {
        _event.frame_ended(); // save call
    }

    void MainWindow::on_frame_ended()
    {
        _view->receive_end();
    }

    void MainWindow::frame_began()
    {
        _event.frame_began(); // save call
    }

    void MainWindow::on_frame_began()
    {
        _view->frame_began();
    }

    void MainWindow::show_region(uint64_t start, uint64_t end, bool keep)
    {
        _view->show_region(start, end, keep);
    }

    void MainWindow::show_wait_trigger()
    {
        _view->show_wait_trigger();
    }

    void MainWindow::repeat_hold(int percent)
    {
        (void)percent;
        _view->repeat_show();
    }

    void MainWindow::decode_done()
    {
        _event.decode_done(); // safe call
    }

    void MainWindow::on_decode_done()
    {
        _protocol_widget->update_model();
    }

    void MainWindow::receive_data_len(quint64 len)
    {
        _event.receive_data_len(len); // safe call
    }

    void MainWindow::on_receive_data_len(quint64 len)
    {
        _view->set_receive_len(len);
    }

    void MainWindow::receive_header()
    {
    }

    void MainWindow::check_usb_device_speed()
    {
        // USB device speed check
        if (_device_agent->is_hardware())
        {
            int usb_speed = LIBUSB_SPEED_HIGH;
            _device_agent->get_config_int32(SR_CONF_USB_SPEED, usb_speed);

            bool usb30_support = false;

            if (_device_agent->get_config_bool(SR_CONF_USB30_SUPPORT, usb30_support))
            {
                dsv_info("The device's USB module version: %d.0", usb30_support ? 3 : 2);

                int cable_ver = 1;
                if (usb_speed == LIBUSB_SPEED_HIGH)
                    cable_ver = 2;
                else if (usb_speed == LIBUSB_SPEED_SUPER)
                    cable_ver = 3;

                dsv_info("The cable's USB port version: %d.0", cable_ver);

                if (usb30_support && usb_speed == LIBUSB_SPEED_HIGH){
                    QString str_err(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_CHECK_USB_SPEED_ERROR),
                        "Plug the device into a USB 2.0 port will seriously affect its performance.\nPlease replug it into a USB 3.0 port."));
                    delay_prop_msg(str_err);
                }
            }
        }
    }

    void MainWindow::trigger_message(int msg)
    {
        _event.trigger_message(msg);
    }

    void MainWindow::on_trigger_message(int msg)
    {
        _session->broadcast_msg(msg);
    }

    void MainWindow::reset_all_view()
    {
        _sampling_bar->reload();
        _view->status_clear();
        _view->reload();
        _view->set_device();
        _trigger_widget->update_view();
        _trigger_widget->device_updated();
        _trig_bar->reload(); 
        _dso_trigger_widget->update_view();
        _measure_widget->reload();

        if (_device_agent->get_work_mode() == ANALOG)
            _view->get_viewstatus()->setVisible(false);
        else
            _view->get_viewstatus()->setVisible(true);
    }

    bool MainWindow::confirm_to_store_data()
    {
        bool ret = false;
        _is_save_confirm_msg = true;

        if (AppConfig::Instance().appOptions.dontAskSaveOnExit || _control_quitting)
        {
            _is_save_confirm_msg = false;
            return false;
        }

        if (_session->have_hardware_data() && _session->is_first_store_confirm())
        {
            // Only popup one time.
            ret =  MsgBox::Confirm(L_S(STR_PAGE_MSG, S_ID(IDS_MSG_SAVE_CAPDATE), "Save captured data?"));

            if (!ret && _is_auto_switch_device)
            {
                dsv_info("The data save confirm end, auto switch to the new device.");
                _is_auto_switch_device = false;

                if (_session->is_working())
                    _session->stop_capture();

                switch_to_next_device();
            }
        }

        _is_save_confirm_msg = false;
        return ret;
    }

    // After the current device was unplugged or a new one was plugged in:
    // normally the last device in the list. While a stacking master is
    // unplugged, DSView waits on the demo device instead, and goes back to the
    // master once it is plugged in again, so its profile restores the stacking
    // setup. A secondary would load the same DSLogic profile and complain about
    // the missing master.
    void MainWindow::switch_to_next_device()
    {
        if (_session->is_working())
            _session->stop_capture();

        if (!_lost_stacking_ports.isEmpty() && device_plugged_in_elsewhere())
        {
            dsv_info("A device was plugged into another port, stop waiting for the stacking master.");
            _lost_stacking_ports.clear();
            _stacking_return_timer.stop();
        }

        if (!_lost_stacking_ports.isEmpty())
        {
            if (return_to_stacking_master(true))
                return;

            if (_device_agent->is_demo())
                return;

            ds_device_handle demo = demo_device_handle();
            if (demo != NULL_HANDLE && _session->set_device(demo)){
                dsv_info("The stacking master was unplugged, wait for it on the demo device.");
                return;
            }
        }

        _session->set_default_device();
    }

    // Notes the USB ports of the stacking setup when its master, the current
    // device, was unplugged
    void MainWindow::note_lost_stacking_master()
    {
        _lost_stacking_ports.clear();
        _stacking_wait_devices.clear();
        _stacking_return_timer.stop();

        const LogicStackingConfig &stacking = _session->logic_stacking_config();
        if (!stacking.enabled || stacking.master_handle != _device_agent->handle() ||
            !LogicStackingConfig::is_port_id(stacking.master_unique_id))
            return;

        for (int analyzer = 0; analyzer < stacking.analyzer_count(); analyzer++){
            if (LogicStackingConfig::is_port_id(stacking.analyzer_unique_id(analyzer)))
                _lost_stacking_ports.append(stacking.analyzer_unique_id(analyzer));
        }

        ds_device_base_info *devices = NULL;
        int count = 0;
        if (ds_get_device_list(&devices, &count) == SR_OK && devices != NULL){
            for (int i = 0; i < count; i++)
                _stacking_wait_devices.push_back(devices[i].handle);
            g_free(devices);
        }
    }

    // Whether a device was plugged in, since the stacking master was
    // unplugged, at a port that isn't one of the stacking setup's
    bool MainWindow::device_plugged_in_elsewhere()
    {
        ds_device_base_info *devices = NULL;
        int count = 0;
        bool elsewhere = false;

        if (ds_get_device_list(&devices, &count) != SR_OK || devices == NULL)
            return false;

        for (int i = 0; i < count && !elsewhere; i++){
            const bool known = std::find(_stacking_wait_devices.begin(), _stacking_wait_devices.end(),
                                         devices[i].handle) != _stacking_wait_devices.end();
            elsewhere = !known &&
                        !_lost_stacking_ports.contains(QString::fromLocal8Bit(devices[i].unique_id));
        }

        g_free(devices);
        return elsewhere;
    }

    // Switches to the device at the unplugged master's USB port. The other
    // analyzers come back one after another, each after its firmware upload,
    // so this waits up to 3 s for them; one still missing then is left for
    // the user to remap. Returns whether DSView switched to the master.
    bool MainWindow::return_to_stacking_master(bool wait_for_secondaries)
    {
        ds_device_base_info *devices = NULL;
        int count = 0;
        ds_device_handle master = NULL_HANDLE;
        int present = 0;

        if (_lost_stacking_ports.isEmpty() ||
            ds_get_device_list(&devices, &count) != SR_OK || devices == NULL)
            return false;

        for (int analyzer = 0; analyzer < _lost_stacking_ports.size(); analyzer++){
            for (int i = 0; i < count; i++){
                if (QString::fromLocal8Bit(devices[i].unique_id) == _lost_stacking_ports[analyzer]){
                    if (analyzer == 0)
                        master = devices[i].handle;
                    present++;
                    break;
                }
            }
        }
        g_free(devices);

        if (master == NULL_HANDLE)
            return false;

        if (present < _lost_stacking_ports.size() && wait_for_secondaries){
            if (!_stacking_return_timer.isActive())
                _stacking_return_timer.start(3000);
            return false;
        }

        _stacking_return_timer.stop();
        dsv_info("The stacking master is plugged in again, switch back to it.");

        if (_session->is_working())
            _session->stop_capture();

        return _session->set_device(master);
    }

    void MainWindow::on_stacking_return_timeout()
    {
        // Only from the demo device DSView waits on
        if (_lost_stacking_ports.isEmpty() || !_device_agent->is_demo())
            return;

        // Not while data is saved or the user is asked to; try again later
        if (_session->is_saving() || _is_save_confirm_msg){
            _stacking_return_timer.start(1000);
            return;
        }

        return_to_stacking_master(false);
    }

    // A stacked analyzer plugged into its USB port again takes its place in
    // the setup, as after a remap in the Stacking dialog
    bool MainWindow::relink_stacking_analyzers()
    {
        if (!_session->relink_stacking_analyzers())
            return false;

        _sampling_bar->update_device_list();
        _sampling_bar->update_sample_rate_list();
        _sampling_bar->reload();
        return true;
    }

    void MainWindow::check_config_file_version()
    {
        auto device_agent = _session->get_device();
        if (device_agent->is_file() && device_agent->is_new_device())
        {
            if (device_agent->get_work_mode() == LOGIC)
            {   
                int version = -1; 
                if (device_agent->get_config_int16(SR_CONF_FILE_VERSION, version))
                {
                    if (version == 1)
                    {
                        QString strMsg(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_CHECK_SESSION_FILE_VERSION_ERROR), 
                        "Current loading file has an old format. \nThis will lead to a slow loading speed. \nPlease resave it after loaded."));
                        MsgBox::Show(strMsg);
                    }
                }
            }
        }
    }

    void MainWindow::load_device_config()
    {   
        _title_ext_string = "";        
        int mode = _device_agent->get_work_mode();
        QString file;

        if (_device_agent->is_hardware())
        { 
            QString ses_name = gen_config_file_path(true);

            bool bExist = false;

            QFile sf(ses_name);
            if (!sf.exists()){
                dsv_info("Try to load the low version profile.");
                ses_name =  gen_config_file_path(false);
            }
            else{
                bExist = true;
            }

            if (!bExist)
            {
                QFile sf2(ses_name);
                if (!sf2.exists()){
                    dsv_info("Try to load the default profile.");
                    ses_name = _file_bar->genDefaultSessionFile();
                }
            } 

            file =  ses_name;
        }
        else if (_device_agent->is_demo())
        {
            QDir dir(GetFirmwareDir());
            if (dir.exists())
            {
                QString ses_name = dir.absolutePath() + "/" 
                            + _device_agent->driver_name() + QString::number(mode) + ".dsc";

                QFile sf(ses_name);
                if (sf.exists()){
                    file = ses_name;
                }
            }
        }

        if (file != ""){
            bool ret = load_config_from_file(file);
            if (ret && _device_agent->is_hardware()){
                _title_ext_string = file;
            }
        }
    }

    QJsonDocument MainWindow::get_config_json_from_data_file(QString file, bool &bSucesss)
    {
        QJsonDocument sessionDoc;
        QJsonParseError error;
        bSucesss = false;

        if (file == ""){
            dsv_err("File name is empty.");
            assert(false);
        }

        auto f_name = pv::path::ConvertPath(file);
        ZipReader rd(f_name.c_str());
        auto *data = rd.GetInnterFileData("session");

        if (data != NULL)
        {
            QByteArray raw_bytes = QByteArray::fromRawData(data->data(), data->size());
            QString jsonStr(raw_bytes.data());
            QByteArray qbs = jsonStr.toUtf8();
            sessionDoc = QJsonDocument::fromJson(qbs, &error);

            if (error.error != QJsonParseError::NoError)
            {
                QString estr = error.errorString();
                dsv_err("File::get_session(), parse json error:\"%s\"!", estr.toUtf8().data());
            }
            else{
                bSucesss = true;
            }

            rd.ReleaseInnerFileData(data);
        }

        return sessionDoc;
    }

    QJsonArray MainWindow::get_decoder_json_from_data_file(QString file, bool &bSucesss)
    {
        QJsonArray dec_array;
        QJsonParseError error;

        bSucesss = false;

        if (file == ""){
            dsv_err("File name is empty.");
            assert(false);
        }

        /* read "decoders" */
        auto f_name = path::ConvertPath(file);
        ZipReader rd(f_name.c_str());
        auto *data = rd.GetInnterFileData("decoders");

        if (data != NULL)
        {
            QByteArray raw_bytes = QByteArray::fromRawData(data->data(), data->size());
            QString jsonStr(raw_bytes.data());
            QByteArray qbs = jsonStr.toUtf8();
            QJsonDocument sessionDoc = QJsonDocument::fromJson(qbs, &error);

            if (error.error != QJsonParseError::NoError)
            {
                QString estr = error.errorString();
                dsv_err("MainWindow::get_decoder_json_from_file(), parse json error:\"%s\"!", estr.toUtf8().data());
            }
            else{
                bSucesss = true;
            }

            dec_array = sessionDoc.array();
            rd.ReleaseInnerFileData(data);
        }

        return dec_array;
    }

    void MainWindow::update_toolbar_view_status()
    {
        _sampling_bar->update_view_status();
        _file_bar->update_view_status();
        _trig_bar->update_view_status();
    }

    void MainWindow::OnMessage(int msg)
    {
        switch (msg)
        {
            case DSV_MSG_DEVICE_LIST_UPDATED:
            {
                _sampling_bar->update_device_list();
                relink_stacking_analyzers();
                break;
            }
            case DSV_MSG_START_COLLECT_WORK_PREV:
            {
                if (_device_agent->get_work_mode() == LOGIC)
                    _trigger_widget->try_commit_trigger();
                else if (_device_agent->get_work_mode() == DSO)
                    _dso_trigger_widget->check_setting();

                _view->capture_init();
                _view->on_state_changed(false);
                break;
            }
            case DSV_MSG_START_COLLECT_WORK:
            {
                _trigger_widget->update_view();
                update_toolbar_view_status();
                _view->on_state_changed(false);
                _protocol_widget->update_view_status();
                break;
            }        
            case DSV_MSG_COLLECT_END:
            {
                prgRate(0);
                _view->repeat_unshow();
                _view->on_state_changed(true);                 
                break;
            }
            case DSV_MSG_END_COLLECT_WORK_PREV:
            {
                // A stopped capture: the trigger dock unlocks at once, whatever
                // follows.
                _trigger_widget->update_view();
                break;
            }
            case DSV_MSG_END_COLLECT_WORK:
            {
                _trigger_widget->update_view();
                update_toolbar_view_status();
                _protocol_widget->update_view_status();   
                break;
            }
            case DSV_MSG_CURRENT_DEVICE_CHANGE_PREV:
            {
                if (_msg != NULL){
                    _msg->close();
                    _msg = NULL;
                }
                _view->hide_calibration();

                _protocol_widget->del_all_protocol();
                _view->reload();
                break;
            }
            case DSV_MSG_CURRENT_DEVICE_CHANGED:
            {
                // Back on the stacking master, or the user chose another device
                if (!_device_agent->is_demo()){
                    _lost_stacking_ports.clear();
                    _stacking_return_timer.stop();
                }

                reset_all_view();
                load_device_config();
                update_title_bar_text();
                _sampling_bar->update_device_list();
                
                _logo_bar->dsl_connected(_session->get_device()->is_hardware());
                update_toolbar_view_status();
                _session->device_event_object()->device_updated();

                if (_device_agent->is_hardware())
                {
                    _session->on_load_config_end();
                }                
                
                if (_device_agent->get_work_mode() == LOGIC && _device_agent->is_file() == false)
                    _view->auto_set_max_scale();

                if (_device_agent->is_file())
                {
                    check_config_file_version();

                    bool bDoneDecoder = false;
                    bool bLoadSuccess = false;
                    QJsonDocument doc = get_config_json_from_data_file(_device_agent->path(), bLoadSuccess);

                    if (bLoadSuccess){
                        load_config_from_json(doc, bDoneDecoder);
                    }

                    if (!bDoneDecoder && _device_agent->get_work_mode() == LOGIC)
                    {                    
                        QJsonArray deArray = get_decoder_json_from_data_file(_device_agent->path(), bLoadSuccess);

                        if (bLoadSuccess){
                            StoreSession ss(_session);
                            ss.load_decoders(_protocol_widget, deArray);
                        }                    
                    }

                    _view->update_all_trace_postion();                
                    QTimer::singleShot(100, this, [this](){
                        _session->start_capture(true);
                    });
                }
                else if (_device_agent->is_demo())
                {
                    if(_device_agent->get_work_mode() == LOGIC)
                    {
                        _pattern_mode = _device_agent->get_demo_operation_mode();
                        _protocol_widget->del_all_protocol();
                        _view->auto_set_max_scale();

                        if(_pattern_mode != "random"){
                        load_demo_decoder_config(_pattern_mode);
                        }
                    }
                }
        
                calc_min_height();

                if (_device_agent->is_hardware() && _device_agent->is_new_device()){
                    check_usb_device_speed();
                }

                break;
            }
            case DSV_MSG_DEVICE_OPTIONS_UPDATED:
            {
                _trigger_widget->device_updated();
                _measure_widget->reload();
                _view->check_calibration();                      
                break;
            }
            case DSV_MSG_DEVICE_DURATION_UPDATED:
            {
                _trigger_widget->device_updated();
                _view->timebase_changed();
                break;
            }
            case DSV_MSG_DEVICE_MODE_CHANGED:
            {
                _view->mode_changed(); 
                reset_all_view();
                load_device_config();
                update_title_bar_text();
                _view->hide_calibration();

                update_toolbar_view_status();
                _sampling_bar->update_sample_rate_list();

                if (_device_agent->is_hardware())
                    _session->on_load_config_end();
                
                if (_device_agent->get_work_mode() == LOGIC)
                    _view->auto_set_max_scale();

                if(_device_agent->is_demo())
                {
                    _pattern_mode = _device_agent->get_demo_operation_mode();
                    _protocol_widget->del_all_protocol();

                    if(_device_agent->get_work_mode() == LOGIC)
                    {
                        if(_pattern_mode != "random"){
                            _device_agent->update();
                            load_demo_decoder_config(_pattern_mode);
                        }
                    }
                }

                calc_min_height();           
                break;
            }
            case DSV_MSG_NEW_USB_DEVICE:
            {
                if (_msg != NULL){
                    _msg->close();
                    _msg = NULL;
                }

                _sampling_bar->update_device_list();

                // A stacked analyzer is back at its USB port and takes its place
                // again; no need to offer switching to it.
                if (relink_stacking_analyzers())
                    break;

                //If the current device is working, do not remind to switch new device.
                if (_session->get_device()->is_hardware() && _session->is_working()){
                    return;
                }

                // If a saving task is running, not need to remind to switch device, 
                // when the task end, the new device will be selected.
                if (_session->get_device()->is_demo() == false && !_is_save_confirm_msg)
                {
                    QString msgText = L_S(STR_PAGE_MSG, S_ID(IDS_MSG_TO_SWITCH_DEVICE), "To switch the new device?");
                    
                    if (MsgBox::Confirm(msgText, "", &_msg, NULL) == false){ 
                        _msg = NULL;
                        return;
                    }
                    _msg = NULL;
                }

                // The store confirm is not processed.
                if (_is_save_confirm_msg){
                    dsv_info("New device attached:Waitting for the confirm box be closed.");
                    _is_auto_switch_device = true; 
                    return;
                }

                if (_session->is_saving()){
                    dsv_info("New device attached:Waitting for store the data. and will switch to new device.");
                    _is_auto_switch_device = true;
                    return;
                }

                int mode = _device_agent->get_work_mode();

                if (mode != DSO && confirm_to_store_data())
                {
                    _is_auto_switch_device = true;

                    if (_session->is_working())
                        _session->stop_capture();

                    on_save();
                }
                else
                {   
                    if (_session->is_working())
                        _session->stop_capture();
                    
                    switch_to_next_device();
                }

                break;
            }
            case DSV_MSG_CURRENT_DEVICE_DETACHED:
            {
                if (_msg != NULL){
                    _msg->close();
                    _msg = NULL;
                }

                note_lost_stacking_master();

                // Save current config, and switch to the last device.
                _session->device_event_object()->device_updated();
                save_config();
                _view->hide_calibration();

                if (_session->is_saving()){
                    dsv_info("Device detached:Waitting for store the data. and will switch to new device.");
                    _is_auto_switch_device = true;
                    return;
                }

                if (confirm_to_store_data()){
                    _is_auto_switch_device = true;
                    on_save();
                }
                else{
                    switch_to_next_device();
                }
                break;
            }
            case DSV_MSG_SAVE_COMPLETE:
            {
                _session->clear_store_confirm_flag();

                if (_is_auto_switch_device)
                {
                    _is_auto_switch_device = false;
                    switch_to_next_device();
                }
                else
                {
                    ds_device_handle devh = _sampling_bar->get_next_device_handle();
                    if (devh != NULL_HANDLE)
                    {
                        dsv_info("Auto switch to the selected device.");
                        _session->set_device(devh);
                    }
                }
                break;
            }
            case DSV_MSG_CLEAR_DECODE_DATA:
            {
                if (_device_agent->get_work_mode() == LOGIC)
                    _protocol_widget->reset_view();
                break;
            }            
            case DSV_MSG_STORE_CONF_PREV:
            {
                if (_device_agent->is_hardware() && _session->have_hardware_data() == false){
                    _sampling_bar->commit_settings();
                }
                break;
            }
            case DSV_MSG_BEGIN_DEVICE_OPTIONS:
            case DSV_MSG_COLLECT_MODE_CHANGED:
            {
                if(_device_agent->is_demo()){
                    _pattern_mode = _device_agent->get_demo_operation_mode();
                }
                if (msg == DSV_MSG_COLLECT_MODE_CHANGED){
                    _trigger_widget->device_updated();
                    _view->update();
                }           
                break;
            }
            case DSV_MSG_END_DEVICE_OPTIONS:
            case DSV_MSG_DEMO_OPERATION_MODE_CHNAGED:
            {
                if(_device_agent->is_demo() &&_device_agent->get_work_mode() == LOGIC){                
                    QString pattern_mode = _device_agent->get_demo_operation_mode();       
                    
                    if(pattern_mode != _pattern_mode)
                    {
                        _pattern_mode = pattern_mode; 

                        _device_agent->update();
                        _session->clear_view_data();
                        _session->init_signals();
                        update_toolbar_view_status();
                        _sampling_bar->update_sample_rate_list();
                        _protocol_widget->del_all_protocol();
                            
                        if(_pattern_mode != "random"){
                            _session->set_collect_mode(COLLECT_SINGLE);
                            load_demo_decoder_config(_pattern_mode);

                            if (msg == DSV_MSG_END_DEVICE_OPTIONS)
                                _session->start_capture(false); // Auto load data.
                        }
                    }                
                }
                calc_min_height();            
                break;
            }
            case DSV_MSG_APP_OPTIONS_CHANGED:
            {
                update_title_bar_text();
                apply_toolbar_icon_size();
                // Recompute trace layout: the inter-channel spacing depends on
                // the channel-divider option (see View::get_signal_margin()).
                _view->signals_changed(NULL);
                _view->viewport_update();
                // The cursor positions follow "Count time from".
                _measure_widget->reCalc();
                break;
            }
            case DSV_MSG_FONT_OPTIONS_CHANGED:
            {
                UiManager::Instance()->Update(UI_UPDATE_ACTION_FONT);          
                update_dock_tab_font();
                break;
            }
            case DSV_MSG_DATA_POOL_CHANGED:
            {
                _view->check_measure();
                break;
            }            
        }
    }

    void MainWindow::calc_min_height()
    {
        if (_frame != NULL)
        {
            if (_device_agent->get_work_mode() == LOGIC)
            {
                int ch_num = _session->get_ch_num(-1);
                int win_height = Base_Height + Per_Chan_Height * ch_num;

                if (win_height < Min_Height)
                    _frame->setMinimumHeight(win_height);
                else
                    _frame->setMinimumHeight(Min_Height);
            }
            else{
                _frame->setMinimumHeight(Min_Height);
            }
        }  
    }

    void MainWindow::delay_prop_msg(QString strMsg)
    {
        // Callers may run on the collect thread (the stacking merger's warnings at
        // the end of a capture). The timer can only be started on the GUI thread,
        // so the text goes there through _event, queued from other threads.
        _event.delay_prop_msg(strMsg);
    }

    void MainWindow::on_delay_prop_msg_request(QString strMsg)
    {
        // GUI thread only, like _strMsg and the timer
        _strMsg = strMsg;
        if (_strMsg != ""){
            _delay_prop_msg_timer.Start(500);
        }
    }

    void MainWindow::on_delay_prop_msg()
    {
        _delay_prop_msg_timer.Stop();

        if (_strMsg != ""){
            MsgBox::Show("", _strMsg, this, &_msg);
            _msg = NULL;
        }            
    }

    void MainWindow::apply_toolbar_icon_size()
    {
        int size = AppConfig::Instance().appOptions.toolbarIconSize;

        if (size <= 0){
            size = _sampling_bar->style()->pixelMetric(QStyle::PM_ToolBarIconSize,
                                                       nullptr, _sampling_bar);
        }

        // Set it on each bar, not only on the window: a bar that inherits the
        // window's size falls back to the style's default when the theme changes.
        const QSize iconSize(size, size);
        setIconSize(iconSize);

        QToolBar *bars[] = {_sampling_bar, _trig_bar, _file_bar, _logo_bar};
        for (QToolBar *bar : bars){
            bar->setIconSize(iconSize);

            // The buttons are added to the bars as widgets, which Qt does not
            // pass the bar's icon size on to. They would keep their old size
            // and draw the new icon size only when next repainted (on hover).
            for (QToolButton *bt : bar->findChildren<QToolButton*>(QString(), Qt::FindDirectChildrenOnly)){
                if (bt->objectName() != "qt_toolbar_ext_button"){
                    bt->setIconSize(iconSize);
                }
            }
        }
    }

    void MainWindow::update_title_bar_text()
    {
          // Set the title
        QString title = QApplication::applicationName() + " v" + QApplication::applicationVersion();
        AppConfig &app = AppConfig::Instance();

        if (_title_ext_string != "" && app.appOptions.displayProfileInBar){
            title += " [" + _title_ext_string + "]";
        }

        if (_lst_title_string != title){
            _lst_title_string = title;

            setWindowTitle(QApplication::translate("MainWindow", title.toLocal8Bit().data(), 0));
            _title_bar->setTitle(this->windowTitle());
        }        
    }

    void MainWindow::load_demo_decoder_config(QString optname)
    { 
        QString file = GetAppDataDir() + "/demo/logic/" + optname + ".demo";
        bool bLoadSurccess = false;

        QJsonArray deArray = get_decoder_json_from_data_file(file, bLoadSurccess);

        if (bLoadSurccess){
            StoreSession ss(_session);
            ss.load_decoders(_protocol_widget, deArray);
        }

        QJsonDocument doc = get_config_json_from_data_file(file, bLoadSurccess);
        if (bLoadSurccess){
            load_channel_view_indexs(doc);
        }
        
        _view->update_all_trace_postion();
    }

    QWidget* MainWindow::GetBodyView()
    {
        return _view;
    }

    void MainWindow::OnWindowsPowerEvent(bool bEnterSleep)
    {
        _session->ProcessPowerEvent(bEnterSleep);
    }
  
} // namespace pv
