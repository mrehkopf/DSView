##
## This file is part of the DSView project.
##
## Copyright (C) 2012 Joel Holdsworth <joel@airwebreathe.org.uk>
## Copyright (C) 2012-2013 Alexandru Gagniuc <mr.nuke.me@gmail.com>
## Copyright (C) 2013-2022 DreamSourceLab <support@dreamsourcelab.com>
##
## This program is free software: you can redistribute it and/or modify
## it under the terms of the GNU General Public License as published by
## the Free Software Foundation, either version 2 of the License, or
## (at your option) any later version.
##
## This program is distributed in the hope that it will be useful,
## but WITHOUT ANY WARRANTY; without even the implied warranty of
## MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
## GNU General Public License for more details.
##
## You should have received a copy of the GNU General Public License
## along with this program.  If not, see <http://www.gnu.org/licenses/>.
##

cmake_minimum_required(VERSION 3.10)

# Keep the source tree clean: all generated files (moc_*, qrc_*, config.h,
# Makefiles) belong in a separate build directory. The executable still
# goes to build.dir/ (see EXECUTABLE_OUTPUT_PATH below).
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
    message(FATAL_ERROR
        "In-source builds are not allowed. Build in ./build instead:\n"
        "  cmake -S . -B build -DCMAKE_BUILD_TYPE=Release\n"
        "  cmake --build build\n"
        "(or just run `make`). CMake has already created CMakeCache.txt and "
        "CMakeFiles/ here - delete them: rm -rf CMakeCache.txt CMakeFiles")
endif()

project(DSView)

#===============================================================================
#= Config Header
#-------------------------------------------------------------------------------

set(DS_TITLE DSView)
set(DS_DESCRIPTION "A GUI for instruments of DreamSourceLab")

set(DS_VERSION_MAJOR 1)
set(DS_VERSION_MINOR 6)
set(DS_VERSION_MICRO 2)
set(DS_VERSION_STRING  ${DS_VERSION_MAJOR}.${DS_VERSION_MINOR}.${DS_VERSION_MICRO})

configure_file (
    ${PROJECT_SOURCE_DIR}/DSView/config.h.in
    ${PROJECT_BINARY_DIR}/DSView/config.h
)

#===============================================================================
#=pkg config
#-------------------------------------------------------------------------------
include(FindPkgConfig)
include(GNUInstallDirs)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/CMake")
#list(APPEND CMAKE_PREFIX_PATH "xxx.cmake find path")

find_package(PkgConfig)

if(NOT PKG_CONFIG_FOUND)
    message(FATAL_ERROR  "Please install pkg-config!")
endif()

#===============================================================================
#= User Options
#-------------------------------------------------------------------------------

set(DISABLE_WERROR TRUE) #Build without -Werror
set(ENABLE_SIGNALS TRUE) #Build with UNIX signals
set(ENABLE_COTIRE FALSE) #Enable cotire
set(ENABLE_TESTS  FALSE) #Enable unit tests

if(WIN32)
    # Windows does not support UNIX signals.
    set(ENABLE_SIGNALS FALSE)
endif()

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING
      "Choose the type of build, options are: None Debug Release RelWithDebInfo MinSizeRel."
      FORCE)
endif()

#===============================================================================
#= first search path
#-------------------------------------------------------------------------------
include_directories(
   ./DSView
   ./libsigrok4DSL
   ./libsigrokdecode4DSL
   ./common
)

#===============================================================================
#= glib-2.0
#-------------------------------------------------------------------------------
pkg_search_module(GLIB glib-2.0)

if(NOT GLIB_FOUND)
    message(FATAL_ERROR  "Please install glib!")
endif()

message("----- glib-2.0:")
message(STATUS "	 includes:" ${GLIB_INCLUDE_DIRS})
message(STATUS "	 libraries:" ${GLIB_LIBDIR}/libglib-2.0.*)
include_directories(${GLIB_INCLUDE_DIRS})
link_directories(${GLIB_LIBDIR})

#===============================================================================
#= python3
#-------------------------------------------------------------------------------
find_package(Python3 COMPONENTS Development QUIET)

if (Python3_FOUND)
    message("----- python3:")
    message(STATUS "	 includes:" ${Python3_INCLUDE_DIRS})
    message(STATUS "	 libraries:" ${Python3_LIBRARIES})
    include_directories(${Python3_INCLUDE_DIRS})
    set(PY_LIB ${Python3_LIBRARIES})
else()
    find_package(PythonLibs 3 QUIET)

    if(PYTHONLIBS_FOUND)
        message("----- python(${PYTHONLIBS_VERSION_STRING}):")
        message(STATUS "	 includes:" ${PYTHON_INCLUDE_DIRS})
        message(STATUS "	 libraries:" ${PYTHON_LIBRARIES})
        include_directories(${PYTHON_INCLUDE_DIRS})
        set(PY_LIB ${PYTHON_LIBRARIES})
    else()
        pkg_search_module(Python3 python3)

        if (Python3_FOUND)
            message("----- python3:")
            message(STATUS "	 includes:" ${Python3_INCLUDE_DIRS})
            message(STATUS "	 libraries:" ${Python3_LIBRARIES})
            include_directories(${Python3_INCLUDE_DIRS})
            set(PY_LIB ${Python3_LIBRARIES})
        else()
            message(FATAL_ERROR  "Please install lib python3!")
        endif()
    endif()
endif()

#===============================================================================
#= FFTW
#-------------------------------------------------------------------------------
find_package(FFTW)

if(NOT FFTW_FOUND)
    message(FATAL_ERROR  "Please install lib fftw!")
endif()

message("----- FFTW:")
message(STATUS "	 includes:" ${FFTW_INCLUDE_DIRS})
message(STATUS "	 libraries:" ${FFTW_LIBRARIES})
include_directories(${FFTW_INCLUDE_DIRS})

#===============================================================================
#= libusb-1.0
#-------------------------------------------------------------------------------
find_package(libusb-1.0)

if(NOT LIBUSB_1_FOUND)
    message(FATAL_ERROR  "Please install libusb!")
endif()

message("----- libusb-1.0:")
message(STATUS "	 includes:" ${LIBUSB_1_INCLUDE_DIRS})
message(STATUS "	 libraries:" ${LIBUSB_1_LIBRARIES})
include_directories(${LIBUSB_1_INCLUDE_DIRS})

#===============================================================================
#= zlib
#-------------------------------------------------------------------------------
find_package(ZLIB QUIET)

if(NOT ZLIB_FOUND)
    message(FATAL_ERROR  "Please install zlib!")
endif()

message("----- zlib:")
message(STATUS "	 includes:" ${ZLIB_INCLUDE_DIRS})
message(STATUS "	 libraries:" ${ZLIB_LIBRARIES})
include_directories(${ZLIB_INCLUDE_DIRS})

#===============================================================================
#= Qt Svg
#
# DSView never calls a Qt Svg function - it only needs the qsvg image and icon
# engine plugins that ship with the module. A plain link would therefore be
# thrown away again by --as-needed (the default on most Linux distros), and
# with no DT_NEEDED entry, dpkg-shlibdeps and the AppImage/DLL bundlers cannot
# tell that libqt6svg6 has to come along. Keep the link explicitly on ELF
# targets so the runtime dependency is recorded.
#-------------------------------------------------------------------------------
macro(ds_link_qt_svg svg_target)
    if(UNIX AND NOT APPLE)
        list(APPEND QT_LIBRARIES -Wl,--no-as-needed ${svg_target} -Wl,--as-needed)
    else()
        list(APPEND QT_LIBRARIES ${svg_target})
    endif()
endmacro()

#===============================================================================
#= Qt6 or Qt5
#
# Prioritize Qt6 for better font rendering on OSX, better Wayland compatibility
# on Linux, and to stay on the actively maintained Qt release on Windows.
#-------------------------------------------------------------------------------
find_package(Qt6Core QUIET)

if(Qt6Core_FOUND)
    message("----- Qt6:")
    message(STATUS "	 includes:" ${Qt6Core_INCLUDE_DIRS})
    find_package(Qt6Widgets REQUIRED)
    find_package(Qt6Gui REQUIRED)
    # The themes and icons are SVG, which Qt can only decode through the qsvg
    # image/icon engine plugins shipping with the Qt Svg module. Requiring it
    # here turns a missing module into a configure error instead of a UI whose
    # checkboxes, combobox arrows and window buttons are silently not painted.
    find_package(Qt6Svg REQUIRED)
    # Local socket for the control interface (pv/control, dsview-ctl).
    find_package(Qt6Network REQUIRED)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${Qt6Widgets_EXECUTABLE_COMPILE_FLAGS}")
    set(QT_INCLUDE_DIRS ${Qt6Gui_INCLUDE_DIRS} ${Qt6Widgets_INCLUDE_DIRS} ${Qt6Svg_INCLUDE_DIRS} ${Qt6Network_INCLUDE_DIRS})
    set(QT_LIBRARIES Qt6::Gui Qt6::Widgets Qt6::Network)
    set(QT_CTL_LIBRARIES Qt6::Core Qt6::Network)
    ds_link_qt_svg(Qt6::Svg)
    if(WIN32)
        find_package(Qt6Core5Compat REQUIRED)
        add_definitions(${Qt6Core5Compat_DEFINITIONS})
        list(APPEND QT_LIBRARIES Qt6::Core5Compat)
        list(APPEND QT_INCLUDE_DIRS ${Qt6Core5Compat_INCLUDE_DIRS})
    endif()
    add_definitions(${Qt6Gui_DEFINITIONS} ${Qt6Widgets_DEFINITIONS})
else()
    find_package(Qt5Core QUIET)
endif()

if(Qt5Core_FOUND)
    message("----- Qt5:")
    message(STATUS "	 includes:" ${Qt5Core_INCLUDE_DIRS})
    find_package(Qt5Widgets REQUIRED)
    find_package(Qt5Gui REQUIRED)
    find_package(Qt5Svg REQUIRED) # see the Qt6 branch above
    find_package(Qt5Network REQUIRED) # see the Qt6 branch above
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${Qt5Widgets_EXECUTABLE_COMPILE_FLAGS}")
    set(QT_INCLUDE_DIRS ${Qt5Gui_INCLUDE_DIRS} ${Qt5Widgets_INCLUDE_DIRS} ${Qt5Svg_INCLUDE_DIRS} ${Qt5Network_INCLUDE_DIRS})
    set(QT_LIBRARIES Qt5::Gui Qt5::Widgets Qt5::Network)
    set(QT_CTL_LIBRARIES Qt5::Core Qt5::Network)
    ds_link_qt_svg(Qt5::Svg)
    add_definitions(${Qt5Gui_DEFINITIONS} ${Qt5Widgets_DEFINITIONS})
endif()

if(NOT Qt5Core_FOUND AND NOT Qt6Core_FOUND)
    message("Error!The qt5 or qt6 can't find, if them has been installed, please append the install path to CMAKE_PREFIX_PATH, the command as:")
    message("list(APPEND CMAKE_PREFIX_PATH \"xxx install path\")" )
    message(FATAL_ERROR  "Can't find Qt5 or Qt6!")
endif()

#===============================================================================
#= boost
#-------------------------------------------------------------------------------
find_package(Boost 1.42 QUIET)

if(NOT Boost_FOUND)
    message(FATAL_ERROR  "Please install boost!")
endif()

message("----- boost:")
message(STATUS "	 includes:" ${Boost_INCLUDE_DIRS})
include_directories(${Boost_INCLUDE_DIRS})

#===============================================================================
#= Dependencies
#-------------------------------------------------------------------------------
find_package(Threads)

#===============================================================================
#= DSView sources
#-------------------------------------------------------------------------------

set(DSView_SOURCES
    DSView/main.cpp
    DSView/dsapplication.cpp
    DSView/pv/log.cpp
    DSView/pv/sigsession.cpp
    DSView/pv/mainwindow.cpp
    DSView/pv/data/snapshot.cpp
    DSView/pv/data/signaldata.cpp
    DSView/pv/data/logicsnapshot.cpp
    DSView/pv/data/logicstackingmerger.cpp
    DSView/pv/data/analogsnapshot.cpp
    DSView/pv/dialogs/deviceoptions.cpp
    DSView/pv/dialogs/stackingoptions.cpp
    DSView/pv/prop/property.cpp
    DSView/pv/prop/int.cpp
    DSView/pv/prop/enum.cpp
    DSView/pv/prop/double.cpp
    DSView/pv/prop/bool.cpp
    DSView/pv/prop/binding/binding.cpp
    DSView/pv/toolbars/samplingbar.cpp
    DSView/pv/view/viewport.cpp
    DSView/pv/view/view.cpp
    DSView/pv/view/timemarker.cpp
    DSView/pv/view/signal.cpp
    DSView/pv/view/ruler.cpp
    DSView/pv/view/timebar.cpp
    DSView/pv/view/logicsignal.cpp
    DSView/pv/view/header.cpp
    DSView/pv/view/cursor.cpp
    DSView/pv/view/analogsignal.cpp
    DSView/pv/prop/binding/deviceoptions.cpp
    DSView/pv/toolbars/trigbar.cpp
    DSView/pv/toolbars/filebar.cpp
    DSView/pv/dock/protocoldock.cpp
    DSView/pv/dock/triggerdock.cpp
    DSView/pv/trigger/buspattern.cpp
    DSView/pv/trigger/decoderbus.cpp
    DSView/pv/dock/measuredock.cpp
    DSView/pv/dock/searchdock.cpp
    DSView/pv/search/searchquery.cpp
    DSView/pv/search/searchengine.cpp
    DSView/pv/search/snapshotsource.cpp
    DSView/pv/search/searchjob.cpp
    DSView/pv/toolbars/logobar.cpp
    DSView/pv/dialogs/about.cpp
    DSView/pv/dialogs/searchdialog.cpp
    DSView/pv/data/dsosnapshot.cpp
    DSView/pv/view/dsosignal.cpp
    DSView/pv/view/dsldial.cpp
    DSView/pv/dock/dsotriggerdock.cpp
    DSView/pv/view/trace.cpp
    DSView/pv/view/selectableitem.cpp
    DSView/pv/data/decoderstack.cpp
    DSView/pv/data/decode/rowdata.cpp
    DSView/pv/data/decode/row.cpp
    DSView/pv/data/decode/decoder.cpp
    DSView/pv/data/decode/annotation.cpp
    DSView/pv/view/decodetrace.cpp
    DSView/pv/prop/binding/decoderoptions.cpp
    DSView/pv/widgets/fakelineedit.cpp
    DSView/pv/widgets/decodermenu.cpp
    DSView/pv/widgets/decodergroupbox.cpp
    DSView/pv/prop/string.cpp
    DSView/pv/dialogs/storeprogress.cpp
    DSView/pv/storesession.cpp
    DSView/pv/view/devmode.cpp
    DSView/pv/dialogs/waitingdialog.cpp
    DSView/pv/dialogs/dsomeasure.cpp
    DSView/pv/dialogs/calibration.cpp
    DSView/pv/data/decodermodel.cpp
    DSView/pv/dialogs/protocollist.cpp
    DSView/pv/dialogs/protocolexp.cpp
    DSView/pv/dialogs/fftoptions.cpp
    DSView/pv/dialogs/dsohistogram.cpp
    DSView/pv/dialogs/chanmeasure.cpp
    DSView/pv/dialogs/refoptions.cpp
    DSView/pv/data/mathstack.cpp
    DSView/pv/view/mathtrace.cpp
    DSView/pv/toolbars/titlebar.cpp
    DSView/pv/mainframe.cpp
    DSView/pv/widgets/border.cpp
    DSView/pv/dialogs/dsmessagebox.cpp
    DSView/pv/dialogs/shadow.cpp
    DSView/pv/dialogs/dsdialog.cpp
    DSView/pv/dialogs/interval.cpp
    DSView/pv/prop/binding/probeoptions.cpp
    DSView/pv/view/viewstatus.cpp
    DSView/pv/dialogs/lissajousoptions.cpp
    DSView/pv/view/lissajoustrace.cpp
    DSView/pv/view/spectrumtrace.cpp
    DSView/pv/data/spectrumstack.cpp
    DSView/pv/dialogs/mathoptions.cpp
    DSView/pv/dialogs/regionoptions.cpp
    DSView/pv/view/xcursor.cpp
    DSView/pv/dock/protocoldock.cpp
    DSView/pv/data/decoderstack.cpp
    DSView/pv/data/decode/annotation.cpp
    DSView/pv/data/decode/decoder.cpp
    DSView/pv/data/decode/row.cpp
    DSView/pv/data/decode/rowdata.cpp
    DSView/pv/prop/binding/decoderoptions.cpp
    DSView/pv/view/decodetrace.cpp
    DSView/pv/widgets/decodergroupbox.cpp
    DSView/pv/widgets/decodermenu.cpp
    DSView/pv/config/appconfig.cpp
    DSView/pv/appcontrol.cpp
    DSView/pv/control/controlmode.cpp
    DSView/pv/control/controlserver.cpp
    DSView/pv/control/controldecoders.cpp
    DSView/pv/control/controldata.cpp
    DSView/pv/dstimer.cpp
    DSView/pv/eventobject.cpp
    DSView/pv/ZipMaker.cpp
    DSView/pv/data/decode/annotationrestable.cpp
    DSView/pv/data/decode/decoderstatus.cpp
    DSView/pv/dock/protocolitemlayer.cpp
    DSView/pv/ui/msgbox.cpp
    DSView/pv/ui/dscombobox.cpp
    DSView/pv/dsvdef.cpp
    DSView/pv/dialogs/applicationpardlg.cpp
    DSView/pv/dock/keywordlineedit.cpp
    DSView/pv/dock/searchcombobox.cpp
    DSView/pv/dialogs/decoderoptionsdlg.cpp
    DSView/pv/utility/encoding.cpp
    DSView/pv/utility/path.cpp
    DSView/pv/utility/array.cpp
    DSView/pv/deviceagent.cpp
    DSView/pv/deviceidentifier.cpp
    DSView/pv/ui/langresource.cpp
    DSView/pv/ui/fn.cpp
    DSView/pv/ui/xtoolbutton.cpp
    DSView/pv/ui/uimanager.cpp
    DSView/pv/ui/popupdlglist.cpp
    DSView/pv/ui/xspinbox.cpp
    DSView/pv/ui/xprogressbar.cpp
    DSView/pv/utility/formatting.cpp
)

set(DSView_HEADERS
    DSView/mystyle.h
    DSView/pv/mainwindow.h
    DSView/pv/control/controlserver.h
    DSView/pv/dialogs/deviceoptions.h
    DSView/pv/dialogs/stackingoptions.h
    DSView/pv/logicstackingconfig.h
    DSView/pv/data/logicstackingmerger.h
    DSView/pv/prop/property.h
    DSView/pv/prop/int.h
    DSView/pv/prop/enum.h
    DSView/pv/prop/double.h
    DSView/pv/prop/bool.h
    DSView/pv/toolbars/samplingbar.h
    DSView/pv/view/viewport.h
    DSView/pv/view/view.h
    DSView/pv/view/timemarker.h
    DSView/pv/view/ruler.h
    DSView/pv/view/timebar.h
    DSView/pv/view/header.h
    DSView/pv/view/cursor.h
    DSView/pv/toolbars/trigbar.h
    DSView/pv/toolbars/filebar.h
    DSView/pv/dock/protocoldock.h
    DSView/pv/dock/triggerdock.h
    DSView/pv/dock/measuredock.h
    DSView/pv/dock/searchdock.h
    DSView/pv/search/searchjob.h
    DSView/pv/toolbars/logobar.h
    DSView/pv/dialogs/about.h
    DSView/pv/dock/dsotriggerdock.h
    DSView/pv/view/trace.h
    DSView/pv/view/selectableitem.h
    DSView/pv/data/decoderstack.h
    DSView/pv/view/decodetrace.h
    DSView/pv/widgets/fakelineedit.h
    DSView/pv/widgets/decodermenu.h
    DSView/pv/widgets/decodergroupbox.h
    DSView/pv/prop/string.h
    DSView/pv/dialogs/storeprogress.h
    DSView/pv/storesession.h
    DSView/pv/view/devmode.h
    DSView/pv/dialogs/waitingdialog.h
    DSView/pv/dialogs/dsomeasure.h
    DSView/pv/dialogs/calibration.h
    DSView/pv/dialogs/protocollist.h
    DSView/pv/dialogs/protocolexp.h
    DSView/pv/dialogs/fftoptions.h
    DSView/pv/data/mathstack.h
    DSView/pv/view/mathtrace.h
    DSView/pv/view/viewstatus.h
    DSView/pv/toolbars/titlebar.h
    DSView/pv/mainframe.h
    DSView/pv/widgets/border.h
    DSView/pv/dialogs/dsmessagebox.h
    DSView/pv/dialogs/shadow.h
    DSView/pv/dialogs/dsdialog.h
    DSView/pv/dialogs/interval.h
    DSView/pv/dialogs/lissajousoptions.h
    DSView/pv/view/lissajoustrace.h
    DSView/pv/view/spectrumtrace.h
    DSView/pv/data/spectrumstack.h
    DSView/pv/dialogs/mathoptions.h
    DSView/pv/dialogs/dsohistogram.h
    DSView/pv/dialogs/chanmeasure.h
    DSView/pv/dialogs/refoptions.h
    DSView/pv/dialogs/regionoptions.h
    DSView/pv/view/xcursor.h
    DSView/pv/view/signal.h
    DSView/pv/view/logicsignal.h
    DSView/pv/view/analogsignal.h
    DSView/pv/view/dsosignal.h
    DSView/pv/dock/protocoldock.h
    DSView/pv/data/decoderstack.h
    DSView/pv/view/decodetrace.h
    DSView/pv/widgets/decodergroupbox.h
    DSView/pv/widgets/decodermenu.h
    DSView/pv/dstimer.h
    DSView/pv/eventobject.h
    DSView/pv/dock/protocolitemlayer.h
    DSView/pv/dock/keywordlineedit.h
    DSView/pv/dock/searchcombobox.h
    DSView/pv/dialogs/decoderoptionsdlg.h
    DSView/pv/ui/xtoolbutton.h
)

#===============================================================================
#= libsigrok4DSL source
#-------------------------------------------------------------------------------
set(libsigrok4DSL_SOURCES
    libsigrok4DSL/version.c
    libsigrok4DSL/strutil.c
    libsigrok4DSL/std.c
    libsigrok4DSL/session_driver.c
    libsigrok4DSL/session.c
    libsigrok4DSL/log.c
    libsigrok4DSL/hwdriver.c
    libsigrok4DSL/error.c
    libsigrok4DSL/backend.c
    libsigrok4DSL/output/output.c
    libsigrok4DSL/input/input.c
    libsigrok4DSL/hardware/demo/demo.c
    libsigrok4DSL/input/in_binary.c
    libsigrok4DSL/input/in_vcd.c
    libsigrok4DSL/input/in_wav.c
    libsigrok4DSL/output/csv.c
    libsigrok4DSL/output/gnuplot.c
    libsigrok4DSL/output/srzip.c
    libsigrok4DSL/output/vcd.c
    libsigrok4DSL/hardware/DSL/dslogic.c
    libsigrok4DSL/hardware/common/usb.c
    libsigrok4DSL/hardware/common/ezusb.c
    libsigrok4DSL/trigger.c
    libsigrok4DSL/dsdevice.c
    libsigrok4DSL/hardware/DSL/dscope.c
    libsigrok4DSL/hardware/DSL/command.c
    libsigrok4DSL/hardware/DSL/dsl.c
    libsigrok4DSL/lib_main.c
)

set(libsigrok4DSL_HEADERS
    libsigrok4DSL/version.h
    libsigrok4DSL/libsigrok-internal.h
    libsigrok4DSL/libsigrok.h
    libsigrok4DSL/config.h
    libsigrok4DSL/hardware/DSL/command.h
    libsigrok4DSL/hardware/DSL/dsl.h
)

#===============================================================================
#= libsigrokdecode4DSL source
#-------------------------------------------------------------------------------
set(libsigrokdecode4DSL_SOURCES
    libsigrokdecode4DSL/type_decoder.c
    libsigrokdecode4DSL/srd.c
    libsigrokdecode4DSL/module_sigrokdecode.c
    libsigrokdecode4DSL/decoder.c
    libsigrokdecode4DSL/error.c
    libsigrokdecode4DSL/exception.c
    libsigrokdecode4DSL/instance.c
    libsigrokdecode4DSL/log.c
    libsigrokdecode4DSL/match.c
    libsigrokdecode4DSL/session.c
    libsigrokdecode4DSL/util.c
    libsigrokdecode4DSL/version.c
)

set(libsigrokdecode4DSL_HEADERS
    libsigrokdecode4DSL/libsigrokdecode-internal.h
    libsigrokdecode4DSL/libsigrokdecode.h
    libsigrokdecode4DSL/config.h
    libsigrokdecode4DSL/version.h
)

#===============================================================================
#= common source
#-------------------------------------------------------------------------------

set(common_SOURCES
    common/minizip/zip.c
    common/minizip/unzip.c
    common/minizip/ioapi.c
    common/log/xlog.c
)

set(common_HEADERS
    common/minizip/zip.h
    common/minizip/unzip.h
    common/minizip/ioapi.h
    common/log/xlog.h
)

#===============================================================================
#= compile config
#-------------------------------------------------------------------------------

set(DSView_FORMS
)

set(DSView_RESOURCES
    DSView/DSView.qrc
    DSView/themes/breeze.qrc
    DSView/languages/language.qrc
)


if(WIN32)
    # Use the DSView icon for the DSView.exe executable.
    set(CMAKE_RC_COMPILE_OBJECT "${CMAKE_RC_COMPILER} -O coff -I${CMAKE_CURRENT_SOURCE_DIR} <SOURCE> <OBJECT>")
    enable_language(RC)
    # app icon
        list(APPEND DSView_SOURCES applogo.rc)
        list(APPEND DSView_SOURCES
            DSView/pv/winnativewidget.cpp
            DSView/pv/winshadow.cpp
        )
        list(APPEND DSView_HEADERS
            DSView/pv/winnativewidget.h
            DSView/pv/winshadow.h
        )
    # USB hotplug, libusb has none on Windows.
    list(APPEND libsigrok4DSL_SOURCES libsigrok4DSL/win32/hotplug_win.c)
    add_definitions(-DHAVE_EXTERN_INIT)
endif()

if(Qt5Core_FOUND)
    qt5_wrap_cpp(DSView_HEADERS_MOC ${DSView_HEADERS})
    qt5_wrap_ui(DSView_FORMS_HEADERS ${DSView_FORMS})
    qt5_add_resources(DSView_RESOURCES_RCC ${DSView_RESOURCES})
endif()

if(Qt6Core_FOUND)
    qt6_wrap_cpp(DSView_HEADERS_MOC ${DSView_HEADERS})
    qt6_wrap_ui(DSView_FORMS_HEADERS ${DSView_FORMS})
    qt6_add_resources(DSView_RESOURCES_RCC ${DSView_RESOURCES})
endif()


add_definitions(${QT_DEFINITIONS})
add_definitions(-Wall -Wextra -Wno-return-type -Wno-ignored-qualifiers)

if(NOT DISABLE_WERROR)
        add_definitions(-Werror)
endif()

set (CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++11")
set (CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=c99")


include_directories(
    ${CMAKE_CURRENT_BINARY_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${Boost_INCLUDE_DIRS}
    ${QT_INCLUDE_DIRS}
)

#===============================================================================
#= Release flags
#-------------------------------------------------------------------------------
set(CMAKE_CXX_FLAGS "-Wall -Wextra")
set(CMAKE_BUILD_TYPE Release)
set(CMAKE_CXX_FLAGS_DEBUG "-g")
set(CMAKE_CXX_FLAGS_RELEASE "-O2")
set(CMAKE_C_FLAGS_RELEASE "-O2 -DNDEBUG")
add_compile_options(-O2)

#===============================================================================
#= Linker Configuration
#-------------------------------------------------------------------------------

set(DSVIEW_LINK_LIBS
    -lz
    -lglib-2.0
    ${CMAKE_THREAD_LIBS_INIT}
    ${QT_LIBRARIES}
    ${LIBUSB_1_LIBRARIES}
    ${FFTW_LIBRARIES}
    ${PY_LIB}
)

if(WIN32)
    # Workaround for a MinGW linking issue.
    list(APPEND PULSEVIEW_LINK_LIBS "-llzma -llcms2")
    # CM_Register_Notification() for USB hotplug.
    list(APPEND DSVIEW_LINK_LIBS cfgmgr32)
endif()

if(APPLE)
    # IOKit location IDs identify the analyzers by their USB port.
    list(APPEND DSVIEW_LINK_LIBS "-framework IOKit" "-framework CoreFoundation")
endif()

add_executable(${PROJECT_NAME}
    ${common_SOURCES}
    ${DSView_SOURCES}
    ${DSView_HEADERS_MOC}
    ${DSView_FORMS_HEADERS}
    ${DSView_RESOURCES_RCC}
    ${libsigrok4DSL_SOURCES}
    ${libsigrokdecode4DSL_SOURCES}
)

target_link_libraries(${PROJECT_NAME} ${DSVIEW_LINK_LIBS})

# A static Qt (MXE) links only the default platform plugin; --headless needs
# the offscreen one as well. Shared builds load it from the plugin folder.
if(Qt6Core_FOUND AND TARGET Qt6::QOffscreenIntegrationPlugin)
    get_target_property(DS_QT_CORE_TYPE Qt6::Core TYPE)
    if(DS_QT_CORE_TYPE STREQUAL "STATIC_LIBRARY")
        qt_import_plugins(${PROJECT_NAME} INCLUDE Qt6::QOffscreenIntegrationPlugin)
    endif()
endif()

if(WIN32)
# Pass -mwindows so that no "DOS box" will open when PulseView is started.
set_target_properties(${PROJECT_NAME} PROPERTIES LINK_FLAGS "-mwindows")
endif()

if(APPLE)
    # An app bundle, DSView.app. The install rules below fill its
    # Contents/Resources; macos/build-app.sh adds the frameworks and Python
    # and signs it.
    if(CMAKE_OSX_DEPLOYMENT_TARGET)
        set(DS_MACOS_MIN_VERSION ${CMAKE_OSX_DEPLOYMENT_TARGET})
    else()
        # Homebrew's libraries need the macOS they were built for.
        execute_process(COMMAND sw_vers -productVersion
                        OUTPUT_VARIABLE DS_MACOS_VERSION
                        OUTPUT_STRIP_TRAILING_WHITESPACE)
        string(REGEX MATCH "^[0-9]+" DS_MACOS_MAJOR "${DS_MACOS_VERSION}")
        set(DS_MACOS_MIN_VERSION "${DS_MACOS_MAJOR}.0")
    endif()
    set_target_properties(${PROJECT_NAME} PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_SOURCE_DIR}/DSView/Info.plist.in
        MACOSX_BUNDLE_BUNDLE_NAME DSView
        MACOSX_BUNDLE_GUI_IDENTIFIER io.github.mrehkopf.dsview
        MACOSX_BUNDLE_ICON_FILE DSView.icns
        MACOSX_BUNDLE_SHORT_VERSION_STRING ${DS_VERSION_STRING}
        MACOSX_BUNDLE_BUNDLE_VERSION ${DS_VERSION_STRING})
endif()

#===============================================================================
#= dsview-ctl: command line client for the control interface
#
# A console program (no -mwindows), so scripts can read its output on Windows
# too. It only needs Qt Core and Network; see doc/control-interface.md.
#-------------------------------------------------------------------------------
add_executable(dsview-ctl DSView/tools/dsview-ctl.cpp)
target_link_libraries(dsview-ctl ${QT_CTL_LIBRARIES})

if(ENABLE_COTIRE)
    include(cotire)
    cotire(${PROJECT_NAME})
endif()

message(STATUS "Output dir: ${CMAKE_CURRENT_SOURCE_DIR}/build.dir")
set(EXECUTABLE_OUTPUT_PATH "${CMAKE_CURRENT_SOURCE_DIR}/build.dir")

#===============================================================================
#= Installation
#-------------------------------------------------------------------------------

if(WIN32)
    # Settings for NSIS to create a Windows installer
    set(CPACK_GENERATOR "NSIS")
    set(CPACK_NSIS_EXECUTABLES_DIRECTORY ".")
    set(CPACK_PACKAGE_EXECUTABLES DSView DSView)
    set(CPACK_CREATE_DESKTOP_LINKS DSView)
    set(CPACK_NSIS_MUI_ICON "${CMAKE_CURRENT_SOURCE_DIR}/logo-win.ico")
    set(CPACK_NSIS_MUI_UNIICON "${CMAKE_CURRENT_SOURCE_DIR}/logo-win.ico")
    set(CPACK_PACKAGE_VENDOR "DreamSourceLab")
    set(CPACK_NSIS_INSTALLED_ICON_NAME "DSView.exe")
    install(TARGETS ${PROJECT_NAME} DESTINATION .)
    install(TARGETS dsview-ctl DESTINATION .)
    install(DIRECTORY DSView/res DESTINATION .)
    install(DIRECTORY DSView/demo DESTINATION .)
    install(DIRECTORY lang DESTINATION .)
    install(DIRECTORY libsigrokdecode4DSL/decoders
            DESTINATION .
            PATTERN "__pycache__" EXCLUDE)
    if(IS_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/cross-compile-windows/python-setup/python-dist)
        install(DIRECTORY cross-compile-windows/python-setup/python-dist/. DESTINATION .)
    endif()
elseif(APPLE)
    # DSView.app in the install prefix, with its data in Contents/Resources,
    # where GetAppDataDir() looks first. macos/build-app.sh makes it
    # self-contained.
    set(DS_BUNDLE_CONTENTS DSView.app/Contents)
    install(TARGETS ${PROJECT_NAME} BUNDLE DESTINATION .)
    install(TARGETS dsview-ctl DESTINATION ${DS_BUNDLE_CONTENTS}/MacOS)
    install(DIRECTORY DSView/res DESTINATION ${DS_BUNDLE_CONTENTS}/Resources)
    install(DIRECTORY DSView/demo DESTINATION ${DS_BUNDLE_CONTENTS}/Resources)
    install(DIRECTORY lang DESTINATION ${DS_BUNDLE_CONTENTS}/Resources)
    install(DIRECTORY libsigrokdecode4DSL/decoders
            DESTINATION ${DS_BUNDLE_CONTENTS}/Resources
            PATTERN "__pycache__" EXCLUDE)
    install(FILES DSView.icns ug25.pdf ug31.pdf DESTINATION ${DS_BUNDLE_CONTENTS}/Resources)
else()
    # Install the executable.
    install(TARGETS ${PROJECT_NAME} DESTINATION bin)
    install(TARGETS dsview-ctl DESTINATION bin)
    install(DIRECTORY DSView/res DESTINATION share/DSView)
    install(DIRECTORY DSView/demo DESTINATION share/DSView)
    install(FILES DSView/icons/logo.svg DESTINATION share/DSView RENAME logo.svg)
    install(FILES DSView/icons/logo.svg DESTINATION share/icons/hicolor/scalable/apps RENAME dsview.svg)
    install(FILES DSView/icons/logo.svg DESTINATION share/pixmaps RENAME dsview.svg)

    if(CMAKE_SYSTEM_NAME MATCHES "Linux")
        install(FILES DSView/DSView.desktop DESTINATION /usr/share/applications RENAME io.github.mrehkopf.dsview.desktop)
        install(FILES DSView/io.github.mrehkopf.dsview.appdata.xml DESTINATION /usr/share/metainfo)

        add_compile_definitions(_DEFAULT_SOURCE)

        # Keep the 60- prefix: the rule's TAG+="uaccess" only takes effect in
        # a file that udev reads before 73-seat-late.rules.
        if(IS_DIRECTORY /usr/lib/udev/rules.d)
            install(FILES DSView/DreamSourceLab.rules DESTINATION /usr/lib/udev/rules.d RENAME 60-dreamsourcelab.rules)
        elseif(IS_DIRECTORY /lib/udev/rules.d)
            install(FILES DSView/DreamSourceLab.rules DESTINATION /lib/udev/rules.d RENAME 60-dreamsourcelab.rules)
        elseif(IS_DIRECTORY /etc/udev/rules.d)
            install(FILES DSView/DreamSourceLab.rules DESTINATION /etc/udev/rules.d RENAME 60-dreamsourcelab.rules)
        endif()

        # Also ship a copy alongside the app itself (share/DSView, same as the
        # other resources installed below), so it ends up inside the AppImage
        # too - unlike the install() rules above, AppImage packaging has no
        # way to place files outside its own AppDir, so this is the only copy
        # an AppImage user has access to. MainFrame::show_driver_hint_once()
        # looks for it here to give AppImage users a one-time copy-paste fix
        # when the system-wide rule (installed above) isn't present.
        install(FILES DSView/DreamSourceLab.rules DESTINATION share/DSView)

    endif()

    install(FILES ug25.pdf DESTINATION share/DSView RENAME ug25.pdf)
    install(FILES ug31.pdf DESTINATION share/DSView RENAME ug31.pdf)

    install(DIRECTORY libsigrokdecode4DSL/decoders DESTINATION share/libsigrokdecode4DSL)
    install(DIRECTORY lang DESTINATION share/DSView)
endif()

#===============================================================================
#= Packaging (handled by CPack)
#-------------------------------------------------------------------------------

set(CPACK_PACKAGE_VERSION_MAJOR ${DS_VERSION_MAJOR})
set(CPACK_PACKAGE_VERSION_MINOR ${DS_VERSION_MINOR})
set(CPACK_PACKAGE_VERSION_PATCH ${DS_VERSION_MICRO})
set(CPACK_PACKAGE_DESCRIPTION_FILE ${CMAKE_CURRENT_SOURCE_DIR}/DSView/README)
set(CPACK_RESOURCE_FILE_LICENSE ${CMAKE_CURRENT_SOURCE_DIR}/DSView/COPYING)
set(CPACK_SOURCE_IGNORE_FILES ${CMAKE_CURRENT_BINARY_DIR} ".gitignore" ".git")
set(CPACK_SOURCE_PACKAGE_FILE_NAME
    "${CMAKE_PROJECT_NAME}-${DS_VERSION_MAJOR}.${DS_VERSION_MINOR}.${DS_VERSION_MICRO}")
set(CPACK_SOURCE_GENERATOR "TGZ")

# Reload udev immediately after installing/removing the .deb, so the
# 60-dreamsourcelab.rules permission fix (see the udev install() rules above)
# takes effect without requiring a reboot or manual `udevadm` invocation.
# CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA is ignored by every generator except DEB,
# so this is safe to set unconditionally.
set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA
    "${CMAKE_CURRENT_SOURCE_DIR}/DSView/packaging/debian/postinst"
    "${CMAKE_CURRENT_SOURCE_DIR}/DSView/packaging/debian/postrm"
)

# Qt loads its platform plugins (libqxcb.so, libqwayland-*.so) via dlopen, so
# shlibdeps can't see them. On Ubuntu 22.04 / Debian 12 they live in the
# separate qt6-qpa-plugins package, which libqt6gui6 doesn't pull in - without
# it the app aborts with "no Qt platform plugin could be initialized". Newer
# releases ship them inside libqt6gui6t64 itself, hence the alternative.
# CPack appends the shlibdeps-discovered dependencies to this list.
if(Qt6Core_FOUND)
    set(CPACK_DEBIAN_PACKAGE_DEPENDS "qt6-qpa-plugins | libqt6gui6t64")
    set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "qt6-wayland")
endif()

include(CPack)

#===============================================================================
#= Tests
#-------------------------------------------------------------------------------

if(ENABLE_TESTS)
    add_subdirectory(test)
    enable_testing()
    add_test(test ${CMAKE_CURRENT_BINARY_DIR}/DSView/test/DSView-test)
endif(ENABLE_TESTS)

