/*
 * This file is part of the DSView project.
 * DSView is based on PulseView.
 *
 * Copyright (C) 2016 DreamSourceLab <support@dreamsourcelab.com>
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

#include "mainframe.h"

#include "toolbars/titlebar.h"
#include "dialogs/dsmessagebox.h"
#include "dialogs/dsdialog.h"
#include "mainwindow.h"

#include <QVBoxLayout>
#include <QEvent>
#include <QMouseEvent>
#include <QHoverEvent>
#include <QPixmap>
#include <QPainter>
#include <QLabel>
#include <QDialogButtonBox>
#include <QBitmap>
#include <QResizeEvent>
#include <QDesktopServices>
#include <QPushButton>
#include <QTimer>
#include <QMessageBox> 
#include <QScreen>
#include <QApplication>
#include <QFile> 
#include <QGuiApplication>
#include <QFont>
#include <algorithm>
#include <QWindow>
#include <QHash>

 #if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
 #include <QDesktopWidget>
 #endif

#include "dsvdef.h"
#include "config/appconfig.h"
#include "ui/msgbox.h"
#include "appcontrol.h"
#include "ui/langresource.h"
#include "log.h"
#include "dialogs/dsdialog.h"
#include "ui/popupdlglist.h"
#include "nativescale.h"
#include "control/controlmode.h"


#ifdef _WIN32
#include "winnativewidget.h"
#include <shobjidl.h>
#endif

namespace pv {

MainFrame::MainFrame()
{
    _layout = NULL;
    _bDraging = false;
    _hit_border = None;
    _freezing = false; 
    _titleBar = NULL;
    _mainWindow = NULL;
    _is_win32_parent_window = false;
    _is_resize_ready = false;   
    _parentNativeWidget = NULL;
    _mainWindow = NULL; 
    _move_start_screen = NULL; 

    _left   = NULL;
    _right  = NULL;
    _top    = NULL;
    _bottom = NULL;
    _top_left = NULL;
    _top_right = NULL;
    _bottom_left = NULL;
    _bottom_right = NULL;

    AppControl::Instance()->SetTopWindow(this);
  
   bool isWin32 = false;
   bool systemWindow = false;
#if defined(Q_OS_LINUX) || defined(Q_OS_DARWIN)
   systemWindow = AppConfig::Instance().IsSystemStyle();
#endif
   setAttribute(Qt::WA_StyledBackground);

#ifdef _WIN32
    setWindowFlags(Qt::FramelessWindowHint);
    _is_win32_parent_window = true;
    _taskbarList3 = NULL;
    isWin32 = true;
#else
    if (systemWindow){
        setWindowFlags(Qt::Window);
    }
    else{
        setWindowFlags(Qt::Window | Qt::FramelessWindowHint | Qt::WindowSystemMenuHint);
        setAttribute(Qt::WA_TranslucentBackground);
    }
    _is_win32_parent_window = false;
#endif
 
#ifdef _WIN32
    if (!_is_win32_parent_window){
        setWindowFlags(Qt::Window | Qt::FramelessWindowHint | Qt::WindowSystemMenuHint | Qt::WindowMinMaxButtonsHint);
        setAttribute(Qt::WA_TranslucentBackground);
    }
#endif
  
   setMinimumWidth(MainWindow::Min_Width);
   setMinimumHeight(MainWindow::Min_Height);  
  
    // Set the window icon
    QIcon icon;
    icon.addFile(QString::fromUtf8(":/icons/logo.svg"), QSize(), QIcon::Normal, QIcon::Off);
    setWindowIcon(icon);
    
    _titleBar = new toolbars::TitleBar(true, this, this, false);
    if (systemWindow){
        _titleBar->set_native();
        _titleBar->hide();
    }
    _mainWindow = new MainWindow(_titleBar, this);
    _mainWindow->setWindowFlags(Qt::Widget);

    QVBoxLayout *vbox = new QVBoxLayout();
    vbox->setContentsMargins(0,0,0,0);
    vbox->setSpacing(0);
    vbox->addWidget(_titleBar);
    vbox->addWidget(_mainWindow);

    _layout = new QGridLayout(this);
    _layout->setSpacing(0);
    _layout->setContentsMargins(0,0,0,0);
 

    if (!systemWindow && (!isWin32 || !_is_win32_parent_window))
    {
        _top_left = new widgets::Border (TopLeft, this);
        _top_left->setFixedSize(Margin, Margin);
        _top_left->installEventFilter(this);
        _top = new widgets::Border (Top, this);
        _top->setFixedHeight(Margin);
        _top->installEventFilter(this);
        _top_right = new widgets::Border (TopRight, this);
        _top_right->setFixedSize(Margin, Margin);
        _top_right->installEventFilter(this);

        _left = new widgets::Border (Left, this);
        _left->setFixedWidth(Margin);
        _left->installEventFilter(this);
        _right = new widgets::Border (Right, this);
        _right->setFixedWidth(Margin);
        _right->installEventFilter(this);

        _bottom_left = new widgets::Border (BottomLeft, this);
        _bottom_left->setFixedSize(Margin, Margin);
        _bottom_left->installEventFilter(this);
        _bottom = new widgets::Border (Bottom, this);
        _bottom->setFixedHeight(Margin);
        _bottom->installEventFilter(this);
        _bottom_right = new widgets::Border (BottomRight, this);
        _bottom_right->setFixedSize(Margin, Margin);
        _bottom_right->installEventFilter(this);

        _layout->addWidget(_top_left, 0, 0);
        _layout->addWidget(_top, 0, 1);
        _layout->addWidget(_top_right, 0, 2);
        _layout->addWidget(_left, 1, 0);
        _layout->addLayout(vbox, 1, 1);
        _layout->addWidget(_right, 1, 2);
        _layout->addWidget(_bottom_left, 2, 0);
        _layout->addWidget(_bottom, 2, 1);
        _layout->addWidget(_bottom_right, 2, 2);
    }
    else{
        _layout->addLayout(vbox, 0, 0);
    }

#ifdef _WIN32
	connect(_mainWindow, SIGNAL(prgRate(int)), this, SLOT(setTaskbarProgress(int)));
#endif

    connect(&_timer, SIGNAL(timeout()), this, SLOT(unfreezing()));

    QTimer::singleShot(2000, this, [this](){
                _is_resize_ready = true;
            });

    installEventFilter(this);

    connect(this, SIGNAL(sig_ParentNativeEvent(int)), this, SLOT(OnParentNaitveWindowEvent(int)));


}

MainFrame::~MainFrame()
{
#ifdef _WIN32
    if (_taskbarList3 != NULL) {
        _taskbarList3->Release();
        _taskbarList3 = NULL;
    }
#endif
}

void MainFrame::MoveWindow(int x, int y)
{
#ifdef _WIN32
    assert(_parentNativeWidget == NULL); // move the window by system.
#endif

    move(x, y);
}

QPoint MainFrame::GetParentPos()
{  
#ifdef _WIN32
    if (_parentNativeWidget != NULL){
        RECT rc;
        qreal k =  window()->devicePixelRatioF();
        GetWindowRect(_parentNativeWidget->Handle(), &rc); 
        return QPoint(FromNativePixels(rc.left, k), FromNativePixels(rc.top, k));
    }
#endif
    
    return pos();
}

bool MainFrame::ParentIsMaxsized()
{
    return IsMaxsized();
}

void MainFrame::MoveBegin()
{
 
}
 
void MainFrame::MoveEnd()
{
    QRect rc = GetFormRegion();

    if (rc.top() < 0){
        dsv_info("The top is out of range.");
        rc.setY(0);
        SetFormRegion(rc.x(), rc.y(), rc.width(), rc.height());
    }

#ifndef _WIN32
    saveNormalRegion();
#endif
}

void MainFrame::OnParentNativeEvent(ParentNativeEvent msg)
{
    sig_ParentNativeEvent((int)msg);
}

void MainFrame::OnParentNaitveWindowEvent(int msg)
{
    (void)msg;
#ifdef _WIN32
    if (_parentNativeWidget != NULL 
            && msg == PARENT_EVENT_DISPLAY_CHANGED){
        
        qApp->processEvents(); //wait the screen dpi ready.

        QTimer::singleShot(100, this, [this](){                
            auto screen = _parentNativeWidget->GetPointScreen();
            if (screen == NULL){
                dsv_info("ERROR: MainFrame::OnParentNaitveWindowEvent, failed to get pointing screen.");
                screen = QGuiApplication::primaryScreen();
            }

            PopupDlgList::TryCloseAllByScreenChanged(screen);
            PopupDlgList::SetCurrentScreen(screen);
           
            _parentNativeWidget->UpdateChildDpi();
            _parentNativeWidget->ResizeChild();
            _parentNativeWidget->ReShowWindow();
        });       
    }
#endif
}
 
void MainFrame::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);

    if (_layout == NULL){
        return;
    }

    if (IsMaxsized()) {
        hide_border();
    }
    else if(IsNormalsized()) {
        show_border();
    }

    _titleBar->setRestoreButton(IsMaxsized());
    _layout->update();
}

// Quit on Ctrl-C or SIGTERM: the normal exit path, but without "Save captured
// data?", and also from under an open dialog.
void MainFrame::QuitWithoutAsking()
{
    // MainWindow keeps its IControlHost methods private.
    control::IControlHost *host = _mainWindow;
    host->control_quit();

    // Closing the main window doesn't end the application while a dialog is
    // still open. This leaves the dialog's event loop too.
    QCoreApplication::quit();
}

void MainFrame::closeEvent(QCloseEvent *event)
{ 
    writeSettings();

    if (_mainWindow->able_to_close()){
        
#ifdef _WIN32
        if (_parentNativeWidget != NULL){
            _parentNativeWidget->SetChildWidget(NULL);
            setVisible(false);
            _parentNativeWidget->Show(false);                   
        }
#endif

        event->accept();
    }
    else{
        event->ignore();
    }
}

void MainFrame::unfreezing()
{
    _freezing = false;
}

void MainFrame::hide_border()
{  
    if (_top_left == NULL)
        return;

    _top_left->setVisible(false);
    _top_right->setVisible(false);
    _top->setVisible(false);
    _left->setVisible(false);
    _right->setVisible(false);
    _bottom_left->setVisible(false);
    _bottom->setVisible(false);
    _bottom_right->setVisible(false);
}

void MainFrame::show_border()
{  
    if (_top_left == NULL)
        return;

    _top_left->setVisible(true);
    _top_right->setVisible(true);
    _top->setVisible(true);
    _left->setVisible(true);
    _right->setVisible(true);
    _bottom_left->setVisible(true);
    _bottom->setVisible(true);
    _bottom_right->setVisible(true);
}

void MainFrame::showNormal()
{
    show_border(); 
    
#ifdef _WIN32
    if (_parentNativeWidget){
        _parentNativeWidget->ShowNormal();
        return;
    }
#endif

    QWidget::showNormal();
}

void MainFrame::showMaximized()
{ 
    hide_border();
 
#ifdef _WIN32
    if (_parentNativeWidget){
        _parentNativeWidget->ShowMax();
        return;
    }
#endif

    QWidget::showMaximized();
}

void MainFrame::showMinimized()
{  
#ifdef _WIN32
    if (_parentNativeWidget){
        _parentNativeWidget->ShowMin();
        return;
    }
#endif

    QWidget::showMinimized();
}

void MainFrame::changeEvent(QEvent *event)
{
    if (event->type() == QEvent::PaletteChange){
        QTimer::singleShot(0, this, [this](){
            if (AppConfig::Instance().IsSystemStyle()){
                UiManager::Instance()->Update(UI_UPDATE_ACTION_THEME);
                update();
            }
        });
    }
    if (event->type() == QEvent::WindowStateChange && _is_resize_ready) {     
        //dsv_info("Window state changed.");
        QWindowStateChangeEvent *stateChangeEvent = static_cast<QWindowStateChangeEvent*>(event);
        if (stateChangeEvent->oldState() & Qt::WindowMaximized 
                && !(windowState() & Qt::WindowMaximized)) {
            
        }       
    }
    QWidget::changeEvent(event);
}

bool MainFrame::eventFilter(QObject *object, QEvent *event)
{ 
    if (_top_left == NULL){
        return QWidget::eventFilter(object, event);
    }
    const QEvent::Type type = event->type();
    const QMouseEvent *const mouse_event = (QMouseEvent*)event;

#ifdef _WIN32
    if (_parentNativeWidget != NULL){
        return QWidget::eventFilter(object, event);
    }
#endif
  
    if (type != QEvent::MouseMove 
        && type != QEvent::MouseButtonPress 
        && type != QEvent::MouseButtonRelease
        && type != QEvent::Leave){
        return QWidget::eventFilter(object, event);
    }

    //when window is maximized, or is moving, call return 
    if (IsMaxsized() || IsMoving()){
       return QWidget::eventFilter(object, event);
    }
 
    if (!_bDraging && type == QEvent::MouseMove && (!(mouse_event->buttons() | Qt::NoButton))){
           if (object == _top_left) {
                _hit_border = TopLeft;
                setCursor(Qt::SizeFDiagCursor);
            } else if (object == _bottom_right) {
                _hit_border = BottomRight;
                setCursor(Qt::SizeFDiagCursor);
            } else if (object == _top_right) {
                _hit_border = TopRight;
                setCursor(Qt::SizeBDiagCursor);
            } else if (object == _bottom_left) {
                _hit_border = BottomLeft;
                setCursor(Qt::SizeBDiagCursor);
            } else if (object == _left) {
                _hit_border = Left;
                setCursor(Qt::SizeHorCursor);
            } else if (object == _right) {
                _hit_border = Right;
                setCursor(Qt::SizeHorCursor);
            } else if (object == _bottom) {
                _hit_border = Bottom;
                setCursor(Qt::SizeVerCursor);
            } else if (object == _top) {
                _hit_border = Top;
                setCursor(Qt::SizeVerCursor);
            } else {
                _hit_border = None;
                setCursor(Qt::ArrowCursor);
            }

            return QWidget::eventFilter(object, event);
    }

  if (type == QEvent::MouseMove) {
 
        QPoint pt;
        int k = 1;
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        pt = mouse_event->globalPosition().toPoint();
#else
        pt = mouse_event->globalPos();
#endif

        int datX = pt.x() - _clickPos.x();
        int datY = pt.y() - _clickPos.y();
        datX /= k;
        datY /= k;
        
        int l = _dragStartRegion.left();
        int t = _dragStartRegion.top();
        int r = _dragStartRegion.right();
        int b = _dragStartRegion.bottom();

         if(mouse_event->buttons().testFlag(Qt::LeftButton)) {

            // Do nothing this time.
            if (_freezing){
                return QWidget::eventFilter(object, event);
            }

            int minW = MainWindow::Min_Width;
            int minH = MainWindow::Min_Height;
          
            switch (_hit_border) {
                case TopLeft:
                    l += datX;
                    t += datY;
                    if (r - l < minW)
                        l = r - minW;
                    if (b - t < minH)
                        t = b - minH;
                   break;

                case BottomLeft:
                    l += datX;
                    b += datY;
                    if (r - l < minW)
                        l = r - minW;
                    if (b - t < minH)
                        b = t + minH;
                   break;

                case TopRight:
                    r += datX;
                    t += datY;
                    if (r - l < minW)
                        r = l + minW;
                    if (b - t < minH)
                        t = b - minH;
                   break;

                case BottomRight:
                    r += datX;
                    b += datY;
                    if (r - l < minW)
                        r = l + minW;
                    if (b - t < minH)
                        b = t + minH;
                   break;

                case Left:
                    l += datX;
                    if (r - l < minW)
                        l = r - minW;                    
                   break;

                case Right:
                    r += datX; 
                    if (r - l < minW)
                        r = l + minW;                     
                   break;

                case Top: 
                    t += datY; 
                    if (b - t < minH)
                        t = b - minH;                    
                   break;

                case Bottom: 
                    b += datY; 
                    if (b - t < minH)
                        b = t + minH;                    
                   break;

                default:
                    r = l;
                   break;
            }

            if (r != l){
                SetFormRegion(l, t, r-l+1, b-t+1);
                #ifndef _WIN32
                    saveNormalRegion();
                #endif
            }            
         
            return true;
        }
    }
    else if (type == QEvent::MouseButtonPress) {
        if (mouse_event->button() == Qt::LeftButton && _hit_border != None) {

            // Wayland forbids clients from setting their own geometry, so the
            // manual per-pixel resize below (computed from raw global mouse
            // deltas) is a no-op/unreliable there, exactly like the manual
            // window move was. Ask the compositor to perform the resize
            // instead, via the same protocol native window-edge resizing uses.
            if (QGuiApplication::platformName().startsWith("wayland", Qt::CaseInsensitive)) {
                QWindow *win = windowHandle();
                if (win != NULL) {
                    static const QHash<int, Qt::Edges> edgeMap = {
                        { TopLeft,     Qt::TopEdge | Qt::LeftEdge },
                        { Top,         Qt::TopEdge },
                        { TopRight,    Qt::TopEdge | Qt::RightEdge },
                        { Right,       Qt::RightEdge },
                        { BottomRight, Qt::BottomEdge | Qt::RightEdge },
                        { Bottom,      Qt::BottomEdge },
                        { BottomLeft,  Qt::BottomEdge | Qt::LeftEdge },
                        { Left,        Qt::LeftEdge },
                    };
                    win->startSystemResize(edgeMap.value(_hit_border));
                    return true;
                }
            }

            _bDraging = true;
        }
        _timer.start(50);

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        _clickPos = mouse_event->globalPosition().toPoint();
#else
        _clickPos = mouse_event->globalPos();
#endif
        _dragStartRegion = GetFormRegion();
    }
    else if (type == QEvent::MouseButtonRelease) {
        if (mouse_event->button() == Qt::LeftButton) {         
            _bDraging = false;
            _timer.stop(); 
        }
    }
    else if (!_bDraging && type == QEvent::Leave) {
        _hit_border = None;
        setCursor(Qt::ArrowCursor);
    } 
    
    return QWidget::eventFilter(object, event);
}

void MainFrame::saveNormalRegion()
{
    if (!_is_resize_ready){
        return;
    } 
    // The offscreen screen's geometry is not the user's.
    if (control::ControlMode::IsHeadless()){
        return;
    }
    if (!IsNormalsized()){
        return;
    } 

    AppConfig &app = AppConfig::Instance();  

#ifdef _WIN32
    if (_parentNativeWidget != NULL){
        RECT rc;
        qreal k = _parentNativeWidget->GetDevicePixelRatio();
        
        GetWindowRect(_parentNativeWidget->Handle(), &rc);
        app.frameOptions.left = FromNativePixels(rc.left, k);
        app.frameOptions.top = FromNativePixels(rc.top, k);
        app.frameOptions.right = FromNativePixels(rc.right, k);
        app.frameOptions.bottom = FromNativePixels(rc.bottom, k);
        app.frameOptions.x = FromNativePixels(rc.left, k);
        app.frameOptions.y = FromNativePixels(rc.top, k);
    }
#endif

    if (_parentNativeWidget == NULL){
        QRect rc = geometry();
        app.frameOptions.left = rc.left();
        app.frameOptions.top = rc.top();
        app.frameOptions.right = rc.right();
        app.frameOptions.bottom = rc.bottom();
        app.frameOptions.x = rc.left();
        app.frameOptions.y = rc.top(); 
    }
}

void MainFrame::writeSettings()
{  
    // The offscreen screen's geometry is not the user's.
    if (control::ControlMode::IsHeadless())
        return;

    AppConfig &app = AppConfig::Instance();
    app.frameOptions.isMax = IsMaxsized();
    app.frameOptions.displayName = windowHandle()->screen()->name();

    if (IsNormalsized() && isVisible()){
        saveNormalRegion();
    }
    app.SaveFrame();

    int x = app.frameOptions.x;
    int y = app.frameOptions.y;
    int w = app.frameOptions.right - app.frameOptions.left;
    int h = app.frameOptions.bottom - app.frameOptions.top;

    dsv_info("Save form, x:%d, y:%d, w:%d, h:%d", x, y, w, h);
}

void MainFrame::ShowFormInit()
{ 
    ReadSettings();

    if (_initWndInfo.r.y < 0){
        _initWndInfo.r.y = 0;
    }

    int x = _initWndInfo.r.x;
    int y = _initWndInfo.r.y;
    int w = _initWndInfo.r.w;
    int h = _initWndInfo.r.h;

    if (w % 2 == 0){
        w++;
    }
    if (h % 2 == 0){
        h++;
    }

    dsv_info("Init form, x:%d, y:%d, w:%d, h:%d, k:%.2f",
             x, y, w, h, (double)_initWndInfo.k);

    bool isWin32 = false;
#ifdef _WIN32
    isWin32 = true;
#endif

    if (_initWndInfo.isMaxSize){
        move(x, y);
        if (isWin32 &&_is_win32_parent_window){
            resize(w, h);
        }
        else{
            showMaximized();
        }      
    }
    else{
        move(x, y);
        resize(w, h);
    }

    // Restore the dockwidget layout only after the window has actually reached its
    // final size. move()/resize()/showMaximized() above can be asynchronous (the
    // window manager negotiates the real geometry later), and
    // QMainWindow::restoreState() sizes the docks relative to the window's size at
    // the moment it is called, so calling it too early collapses the dock widths.
    MainWindow *mainWindow = _mainWindow;
    QTimer::singleShot(0, this, [mainWindow](){
        mainWindow->restore_dock();
    });

    // Delayed past ShowHelpDocAsync()'s 300ms so the two one-time startup
    // notices (help doc, driver hint) don't pop up on top of each other.
    QTimer::singleShot(800, this, [this](){
        show_driver_hint_once();
    });

    if (!_is_win32_parent_window){
        QWidget::show();
        return;
    }

#ifdef _WIN32
    if (_is_win32_parent_window){
        AttachNativeWindow();
    }
#endif 
}

void MainFrame::AttachNativeWindow()
{
#ifdef _WIN32 

    assert(_parentNativeWidget == NULL);

    qreal k = _initWndInfo.k;
    int x = ToNativePixels(_normalRegion.x, k);
    int y = ToNativePixels(_normalRegion.y, k);
    int w = ToNativePixels(_normalRegion.x + _normalRegion.w, k) - x;
    int h = ToNativePixels(_normalRegion.y + _normalRegion.h, k) - y;

  
    QColor bkColor = AppConfig::Instance().GetStyleColor(); 
    WinNativeWidget *nativeWindow = new WinNativeWidget(x, y, w, h, bkColor);
    nativeWindow->setGeometry(x, y, w, h);

    if (nativeWindow->Handle() == NULL){
        dsv_info("ERROR: native window is invalid.");
        return;
    }
  
    //check the normal region
    QScreen *scr = nativeWindow->GetPointScreen();
    if (scr != NULL){
        QRect full_rc = scr->availableGeometry();
        PopupDlgList::SetCurrentScreen(scr);

        if (full_rc.width() - _normalRegion.w < 100 && !_initWndInfo.isMaxSize)
        {  
            int w1 = full_rc.width() / 1.5;
            int h1 = full_rc.height() / 1.5;
            int x1 = full_rc.left() + (full_rc.width() - w1) / 2;
            int y1 = full_rc.top() + (full_rc.height() - h1) / 2; 
            int x2 = full_rc.left() + ToNativePixels((full_rc.width() - w1) / 2, k);
            int y2 = full_rc.top() + ToNativePixels((full_rc.height() - h1) / 2, k);

            this->move(x1, y1);
            this->resize(w1,w1);
            nativeWindow->setGeometry(x2 , y2 , ToNativePixels(w1, k), ToNativePixels(h1, k));

            dsv_info("%s:Reset the normal region, x:%d, y:%d, w:%d, h:%d",
                        scr->name().toStdString().c_str(),
                        x1, y1, w1, h1);
        }
    }
    else{
        dsv_info("ERROR: get point screen error.");
    }

    //Show the qt window before bind parent, the icon can show at the task bar first time.
    QWidget::show();

    nativeWindow->SetChildWidget(this);
    nativeWindow->SetNativeEventCallback(this);
    nativeWindow->UpdateChildDpi();
    nativeWindow->SetTitleBarWidget(_titleBar);
    _titleBar->EnableAbleDrag(false);
  
    setWindowFlags(Qt::FramelessWindowHint);
    SetWindowLong((HWND)winId(), GWL_STYLE, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS);    
    SetParent((HWND)winId(), nativeWindow->Handle());

    setVisible(true);

    if (_initWndInfo.isMaxSize){
        nativeWindow->ShowMax();
    }
    else{
        nativeWindow->Show(true);
    }
    nativeWindow->ResizeChild();

    setVisible(true);

    nativeWindow->SetBorderColor(QColor(0x80, 0x80, 0x80));
    _parentNativeWidget = nativeWindow;

    //Make sure the shadow displayed at a right position fisrt time for windows 10.
    QTimer::singleShot(100, this, [this](){
                _parentNativeWidget->ResizeChild();
            });

#endif
}

void MainFrame::SetFormRegion(int x, int y, int w, int h)
{
   #ifdef _WIN32

   if (_parentNativeWidget != NULL){
        qreal k = _parentNativeWidget->GetDevicePixelRatio();
        
        // Convert the edges, not the size, see nativescale.h.
        int nx = ToNativePixels(x, k);
        int ny = ToNativePixels(y, k);
        w = ToNativePixels(x + w, k) - nx;
        h = ToNativePixels(y + h, k) - ny;
        x = nx;
        y = ny;
 
        _parentNativeWidget->setGeometry(x, y, w, h);

        return;
   } 
   #endif
  
   setGeometry(x, y, w, h);
}

QRect MainFrame::GetFormRegion()
{
    QRect rc;

#ifdef _WIN32

    if (_parentNativeWidget != NULL){
        qreal k = _parentNativeWidget->GetDevicePixelRatio();
        RECT r; 
        GetWindowRect(_parentNativeWidget->Handle(), &r); 
        // Convert the edges, not the size, see nativescale.h.
        int x = FromNativePixels(r.left, k);
        int y = FromNativePixels(r.top, k);
        int w = FromNativePixels(r.right, k) - x;
        int h = FromNativePixels(r.bottom, k) - y;
        rc = QRect(x, y, w, h);
    }
    else{
        rc = geometry();
    }
#else
    rc = geometry();  
#endif

    return rc;
}

bool MainFrame::IsMaxsized()
{
#ifdef _WIN32
    if (_parentNativeWidget != NULL){
        return _parentNativeWidget->IsMaxsized();
    }
#endif

    return QWidget::isMaximized();
}

bool MainFrame::IsNormalsized()
{
#ifdef _WIN32
    if (_parentNativeWidget != NULL){
        return _parentNativeWidget->IsNormalsized();
    }
#endif

    if (!QWidget::isMaximized() && !QWidget::isMinimized()){
        return true;
    }
    return false;
}

bool MainFrame::IsMoving()
{
    return _titleBar->IsMoving();
}

void MainFrame::ReadSettings()
{
    AppConfig &app = AppConfig::Instance();

    // The history scale region.
    int left = app.frameOptions.left;
    int top = app.frameOptions.top;
    int right = app.frameOptions.right;
    int bottom = app.frameOptions.bottom;
    int x = app.frameOptions.x;
    int y = app.frameOptions.y;
    QString lstDisplayName = app.frameOptions.displayName;

    if (x == NO_POINT_VALUE){
        x = left;
        y = top;
    }

    dsv_info("Read region info, x:%d, y:%d, w:%d, h:%d, isMax:%d",
            x, y, right-left, bottom-top, app.frameOptions.isMax);

    if (lstDisplayName != ""){
        dsv_info("Last display:%s", lstDisplayName.toStdString().c_str());
    }

    bool bReset = false;
    int scrIndex = -1;
    qreal k = 1;
    qreal zoomk = 1;
    QString scrName = "";
    QRect full_rect = QRect(0,0,0,0);
    QScreen *screen = NULL;
    
    for (int i=0; i<QGuiApplication::screens().size(); i++){
        QRect rc  = QGuiApplication::screens().at(i)->availableGeometry();      
        QString name = QGuiApplication::screens().at(i)->name();

        if (name == lstDisplayName){
            scrIndex = i;
        }

        dsv_info("Screen name:%s, region, left:%d, top:%d, width:%d, height:%d",
            name.toStdString().c_str(), rc.left(), rc.top(), rc.width(), rc.height() );
    }
 
    if (scrIndex == -1){
        bReset = true;
        screen = QGuiApplication::primaryScreen(); 
    }
    else{      
        screen = QGuiApplication::screens().at(scrIndex);      
    }

    full_rect = screen->availableGeometry();
    k = screen->devicePixelRatio();
    scrName = screen->name();

#ifdef _WIN32
    if (_is_win32_parent_window){
        zoomk = k;
    }
#endif
    
    QRect winRc = {ToNativePixels(x, zoomk), ToNativePixels(y, zoomk), right-left, bottom-top};

    if (!bReset){
        QRect inrc = full_rect.intersected(winRc);
        if (inrc.width() < 70 || inrc.height() < 70 || winRc.width() < 300){
            bReset = true;
        }
    }

    _initWndInfo.r.x = 0;
    _initWndInfo.r.y = 0;
    _initWndInfo.r.w = 0;
    _initWndInfo.r.h = 0;
    _initWndInfo.isMaxSize = false;
 
    if (app.frameOptions.isMax)
    {
        _initWndInfo.r.x = full_rect.left();
        _initWndInfo.r.y = full_rect.top();
        _initWndInfo.r.w = full_rect.width();
        _initWndInfo.r.h = full_rect.height();
        _initWndInfo.isMaxSize = true;

        _normalRegion.x = x;
        _normalRegion.y = y;
        _normalRegion.w = right-left;
        _normalRegion.h = bottom-top;

        QRect inrc = full_rect.intersected(winRc);
        if (inrc.width() < 70 || inrc.height() < 70 || winRc.width() < 100){
            _normalRegion.x = full_rect.left() 
                        + ToNativePixels((full_rect.width() - _normalRegion.w) / 2, zoomk);
            _normalRegion.y = full_rect.top() 
                        + ToNativePixels((full_rect.height() - _normalRegion.h) / 2, zoomk);

            _normalRegion.x = FromNativePixels(_normalRegion.x, zoomk);
            _normalRegion.y = FromNativePixels(_normalRegion.y, zoomk);
        }

        dsv_info("Show as max, screen:%s, x:%d, y:%d, w:%d, h:%d", 
            scrName.toStdString().c_str(), full_rect.x(), full_rect.y(),
            full_rect.width(), full_rect.height());
    }
    else if (bReset)
    {
        int w = full_rect.width() / 1.5;
        int h = full_rect.height() / 1.5;
        int x0 = full_rect.left() + ToNativePixels((full_rect.width() - w) / 2, zoomk);
        int y0 = full_rect.top() + ToNativePixels((full_rect.height() - h) / 2, zoomk);
 
        _initWndInfo.r.x = FromNativePixels(x0, zoomk);
        _initWndInfo.r.y = FromNativePixels(y0, zoomk);
        _initWndInfo.r.w = w;
        _initWndInfo.r.h = h;
        _normalRegion = _initWndInfo.r;

        dsv_info("Reset, screen:%s, x:%d, y:%d, w:%d, h:%d", 
            scrName.toStdString().c_str(), full_rect.left(), full_rect.top(),
             full_rect.width(), full_rect.height());
    }
    else
    {
#ifdef _WIN32
        if (y != NO_POINT_VALUE){
            _initWndInfo.r.x = x;
            _initWndInfo.r.y = y;
        }
        else{
            _initWndInfo.r.x = left;
            _initWndInfo.r.y = top;
        }
#else
        _initWndInfo.r.x = left;
        _initWndInfo.r.y = top;
#endif 
        _initWndInfo.r.w = right - left;
        _initWndInfo.r.h = bottom - top;
        _normalRegion = _initWndInfo.r; 
 
        dsv_info("Restore, screen:%s, x:%d, y:%d, w:%d, h:%d", 
            scrName.toStdString().c_str() ,full_rect.left(), full_rect.top(), 
            full_rect.width(), full_rect.height());
    }

    dsv_info("Normal region, x:%d, y:%d, w:%d, h:%d",
       _normalRegion.x, _normalRegion.y, _normalRegion.w, _normalRegion.h);

    _titleBar->setRestoreButton(app.frameOptions.isMax);
    _initWndInfo.k = k;
}

#ifdef _WIN32
void MainFrame::showEvent(QShowEvent *event)
{
    // Taskbar Progress Effert for Win7 and Above, via native ITaskbarList3 COM interface
    if (_taskbarList3 == NULL) {
        if (SUCCEEDED(CoCreateInstance(CLSID_TaskbarList, NULL, CLSCTX_INPROC_SERVER,
                IID_ITaskbarList3, (void**)&_taskbarList3))) {
            if (FAILED(_taskbarList3->HrInit())) {
                _taskbarList3->Release();
                _taskbarList3 = NULL;
            }
        }
    }
    event->accept();
}
#endif

void MainFrame::setTaskbarProgress(int progress)
{
#ifdef _WIN32
    if (_taskbarList3 == NULL)
        return;

    HWND hwnd = (HWND)winId();

    if (progress > 0) {
        _taskbarList3->SetProgressState(hwnd, TBPF_NORMAL);
        _taskbarList3->SetProgressValue(hwnd, (ULONGLONG)progress, 100);
    } else {
        _taskbarList3->SetProgressState(hwnd, TBPF_NOPROGRESS);
    }
#else
	(void)progress;
#endif
}

void MainFrame::ShowHelpDocAsync()
{
    QTimer::singleShot(300, this, [this](){
                show_doc();
            });
}

void MainFrame::show_doc()
{
     AppConfig &app = AppConfig::Instance(); 
     int lan = app.frameOptions.language;
      
    if (app.userHistory.showDocuments) {
        dialogs::DSDialog dlg(this, true);
        dlg.setTitle(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_DOCUMENT), "Document"));

        QString path = GetAppDataDir() + "/showDoc" + QString::number(lan)+ ".png";
        if (!QFile::exists(path)){
            path = ":/icons/showDoc"+QString::number(lan)+".png";
        }

        QLabel tipsLabel;
        tipsLabel.setPixmap(path);

        QMessageBox msg;
        // Embedded button row: never create another native message window.
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
        msg.setOption(QMessageBox::Option::DontUseNativeDialog);
#endif
        msg.setWindowFlags(Qt::Widget);
        msg.setContentsMargins(0, 0, 0, 0);
       
        QPushButton *noMoreButton = msg.addButton(L_S(STR_PAGE_MSG, S_ID(IDS_MSG_NOT_SHOW_AGAIN), "Don't Show Again"), QMessageBox::ActionRole);
        msg.addButton(L_S(STR_PAGE_MSG, S_ID(IDS_MSG_IGNORE), "Ignore"), QMessageBox::ActionRole);
        QPushButton *openButton = msg.addButton(L_S(STR_PAGE_MSG, S_ID(IDS_MSG_OPEN), "Open"), QMessageBox::ActionRole);

        QVBoxLayout layout;
        layout.addWidget(&tipsLabel);
        layout.addWidget(&msg, 0, Qt::AlignRight);
        layout.setContentsMargins(0, 0, 0, 0);

        dlg.layout()->addLayout(&layout);
        connect(&msg, SIGNAL(buttonClicked(QAbstractButton*)), &dlg, SLOT(accept()));

        dlg.exec();

        if (msg.clickedButton() == openButton) {
            _mainWindow->openDoc();
        }
        if (msg.clickedButton() == noMoreButton){
            app.userHistory.showDocuments = false;
            app.SaveHistory();
        }   
    }
}

void MainFrame::show_driver_hint_once()
{
#ifdef Q_OS_DARWIN
    // libusb opens the devices on macOS as they are: no driver or rule needed.
    return;
#endif

    AppConfig &app = AppConfig::Instance();
    if (!app.userHistory.showDriverHint)
        return;

    QString text;

#ifdef _WIN32
    // Skip entirely if this is an installed copy from the Inno Setup
    // installer (installer/windows/dsview.iss) - it already stages the
    // WinUSB driver via pnputil during setup, so there's nothing to warn
    // about. Only the portable zip (which can't run pnputil unelevated)
    // needs the hint below.
    if (QFile::exists(QCoreApplication::applicationDirPath()
                       + "/installed_via_setup.marker"))
        return;

    // Unlike Linux (a udev rule granting access), Windows needs an actual
    // WinUSB driver bound to the device before libusb can open it at all -
    // there is no generic "any USB device just works" path. The installer
    // sets this up automatically; the portable zip build does not.
    text = L_S(STR_PAGE_MSG, S_ID(IDS_MSG_DRIVER_HINT_WIN),
        "DreamSourceLab hardware needs a WinUSB driver to be recognized by "
        "Windows. If your device does not appear in the device list, install "
        "a WinUSB driver for it (for example with the free 'Zadig' tool), "
        "then reconnect the device.");
#else
    // Skip entirely if the udev rule is already active system-wide (a
    // .deb/source "make install" already places it there) - nothing to warn
    // the user about in that case.
    static const char *rule_paths[] = {
        "/usr/lib/udev/rules.d/60-dreamsourcelab.rules",
        "/lib/udev/rules.d/60-dreamsourcelab.rules",
        "/etc/udev/rules.d/60-dreamsourcelab.rules",
    };
    for (const char *p : rule_paths) {
        if (QFile::exists(p))
            return;
    }

    // A copy of the rule ships in share/DSView next to the executable in
    // every Linux packaging (system install, .deb, AppImage - see the
    // install() rule in CMakeLists.txt); a plain uninstalled dev build won't
    // have it, so fall back to printing the one-line rule to create by hand.
    const QString bundled = QCoreApplication::applicationDirPath()
        + "/../share/DSView/DreamSourceLab.rules";

    if (QFile::exists(bundled)) {
        // The rule must be installed as 60-dreamsourcelab.rules: its
        // TAG+="uaccess" only works in a file that sorts before
        // 73-seat-late.rules (see the rule file). And the shell, not sudo,
        // opens the bundled file: root can't read the AppImage's FUSE
        // mount, which is mounted without allow_other.
        text = QString(L_S(STR_PAGE_MSG, S_ID(IDS_MSG_DRIVER_HINT_LINUX_BUNDLED),
            "DreamSourceLab hardware needs a udev rule granting USB access, "
            "which was not found on this system (this is normal when running "
            "the AppImage). To install it, run:\n\n"
            "sudo tee /etc/udev/rules.d/60-dreamsourcelab.rules < \"%1\" && "
            "sudo udevadm control --reload-rules"))
            .arg(bundled);
    } else {
        text = L_S(STR_PAGE_MSG, S_ID(IDS_MSG_DRIVER_HINT_LINUX),
            "DreamSourceLab hardware needs a udev rule granting USB access, "
            "which was not found on this system. Create "
            "/etc/udev/rules.d/60-dreamsourcelab.rules with the following "
            "line, then run 'sudo udevadm control --reload-rules':\n\n"
            "SUBSYSTEM==\"usb\", ATTRS{idVendor}==\"2a0e\", TAG+=\"uaccess\"");
    }
#endif

    QMessageBox msg(this);
    msg.setWindowTitle(L_S(STR_PAGE_MSG, S_ID(IDS_MSG_DRIVER_HINT_TITLE),
                           "Hardware driver note"));
    msg.setText(text);
    QPushButton *noMoreButton = msg.addButton(
        L_S(STR_PAGE_MSG, S_ID(IDS_MSG_NOT_SHOW_AGAIN), "Don't Show Again"),
        QMessageBox::ActionRole);
    msg.addButton(L_S(STR_PAGE_MSG, S_ID(IDS_MSG_IGNORE), "Ignore"),
                  QMessageBox::ActionRole);

    // A plain QMessageBox, so DSMessageBox's non-interactive check doesn't
    // cover it. Keep showDriverHint set for the next interactive start.
    if (control::ControlMode::IsNonInteractive()){
        control::ControlMode::RecordSuppressedDialog(msg.windowTitle(), text);
        return;
    }

    msg.exec();

    if (msg.clickedButton() == noMoreButton) {
        app.userHistory.showDriverHint = false;
        app.SaveHistory();
    }
}

QWidget* MainFrame::GetMainWindow()
{
    return _mainWindow;
}

QWidget* MainFrame::GetBodyView()
{
    return _mainWindow->GetBodyView();
}

#ifdef _WIN32
bool MainFrame::nativeEvent(const QByteArray &eventType, void *message, MESSAGE_RESULT_PTR result)
{
    if (_parentNativeWidget != NULL)
    { 
        MSG *msg = static_cast<MSG*>(message);
        HWND hwnd = _parentNativeWidget->Handle(); 

        switch (msg->message)
        {
            case WM_NCMOUSEMOVE:
            case WM_NCLBUTTONDOWN:
            case WM_NCLBUTTONUP:
            case WM_NCLBUTTONDBLCLK:
            case WM_NCHITTEST:
            {
                *result = (MESSAGE_RESULT_TYPE)SendMessageW(hwnd,
                        msg->message, msg->wParam, msg->lParam);
                return true;
            }           
        }
    } 
 
    return QWidget::nativeEvent(eventType, message, result);
}
#endif

} // namespace pv
