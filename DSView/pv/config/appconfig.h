/*
 * This file is part of the DSView project.
 * DSView is based on PulseView.
 * 
 * Copyright (C) 2021 DreamSourceLab <support@dreamsourcelab.com>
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

#pragma once

#include <string>
#include <vector>
#include <QString>
#include <QByteArray>
#include <QColor>

#define LAN_CN  25
#define LAN_EN  31
#define LAN_DE  7

#define THEME_STYLE_SYSTEM "system"
#define THEME_STYLE_DARK   "dark"
#define THEME_STYLE_LIGHT  "light"
#define THEME_STYLE_LATTE  "latte"
#define THEME_STYLE_FRAPPE "frappe"

#define APP_NAME  "DSView"

#define RULER_UNIT_SAMPLES "Samples"
#define RULER_UNIT_TIME    "Time"

// Range of AppOptions::toolbarIconSize; 0 means the style's default.
#define MinToolbarIconSize 16
#define MaxToolbarIconSize 64

//--------------------api---
QString GetIconPath();
QString GetAppDataDir();
QString GetFirmwareDir();
QString GetUserDataDir();
QString GetDecodeScriptDir();
QString GetProfileDir();

//------------------class
  
class StringPair
{
public:
   StringPair(const std::string &key, const std::string &value);
   std::string m_key;
   std::string m_value;
};


#define APP_CONFIG_VERSION  3
#define NO_POINT_VALUE  -10000

// Default colours for the logic trace levels and the fill under high levels.
// The greys work on light and dark backgrounds alike.
#define DEFAULT_LOGIC_HIGH_COLOR  QColor(0x00, 0xC0, 0x00)
#define DEFAULT_LOGIC_LOW_COLOR   QColor(0x7E, 0x7E, 0x7E)
#define DEFAULT_LOGIC_FILL_COLOR  QColor(0x80, 0x80, 0x80, 0x40)

struct AppOptions
{   
    int   version;
    bool  quickScroll;
    bool  originalData;
    bool  ableSaveLog;
    bool  appendLogMode;
    int   logLevel;
    bool  transDecoderDlg;
    bool  trigPosDisplayInMid;
    bool  displayProfileInBar;
    bool  swapBackBufferAlways;
    bool  autoScrollLatestData;
    bool  verticalScrollIsZoom;
    float fontSize;
    int   toolbarIconSize; // in px, 0 = the style's default
    float traceHeightFactor;
    QString rulerTimeUnits;
    bool rulerTimeFromStart; // logic: times count from the capture start, not the trigger
    bool antialias;
    int minDecoderFontWidthPercent;
    int maxDecoderFontWidthPercent;
    bool decoderDynamicFontWidth;
    bool dontAskSaveOnExit;
    float logicSignalLineWidth;
    bool logicChannelDivider;
    bool logicThickHighLevel;
    bool colorLogicHigh;    // high levels in logicHighColor, not the channel colour
    bool colorLogicLow;     // low levels in logicLowColor
    QColor logicHighColor;
    QColor logicLowColor;
    bool fillLogicHigh;     // shade the area under high levels in logicFillColor
    QColor logicFillColor;  // with alpha
    bool logicSampleDots;   // dot at each sample when zoomed in far enough
    bool logicSnapVScroll;  // snap to trace tops when the scroll bar is released
    bool showTimeBar;       // the whole capture in a bar above the ruler
    bool cursorDeltaBand;   // logic: shade cursor pairs, with the time between them on hover
    bool triggerLine;       // logic: the trigger as a solid line
    bool dsoSplitChannels;
    float dsoSignalLineWidth;
    bool dsoSampleDots;
    int dsoPersistenceMs; // 0 = off; fade-out time of previous scope frames
    std::vector<StringPair> m_protocolFormats;
};
 
 // The dock pannel open status.
 struct DockOptions
 {
  bool        decodeDock;
  bool        triggerDock;
  bool        measureDock;
  bool        searchDock;
};

struct FrameOptions
{ 
  QString     style;
  int         language; 
  int         left; //frame region
  int         top;
  int         right;
  int         bottom;
  int         x;
  int         y;
  int         ox;
  int         oy;
  bool        isMax;
  QString     displayName;
  QByteArray  windowState;

  DockOptions   _logicDock;
  DockOptions   _analogDock;
  DockOptions   _dsoDock;
};

struct UserHistory
{ 
  QString   exportDir;
  QString   saveDir;
  bool      showDocuments;
  QString   screenShotPath;
  QString   sessionDir;
  QString   openDir;
  QString   protocolExportPath;
  QString   protocolExportSeparator;
  QString   exportFormat;
  bool      showDriverHint;
};

struct FontParam
{
  QString   name;
  float     size;
};

struct FontOptions
{
  FontParam toolbar;
  FontParam channelLabel;
  FontParam channelBody;
  FontParam ruler;
  FontParam title;
  FontParam other;
};

class AppConfig
{
private:
  AppConfig();
  ~AppConfig();
  AppConfig(AppConfig &o);

public:
  static AppConfig &Instance();

  void LoadAll();
  void SaveApp();  
  void SaveHistory();
  void SaveFrame();
  
  void SetProtocolFormat(const std::string &protocolName, const std::string &value);
  std::string GetProtocolFormat(const std::string &protocolName); 

  inline bool IsLangCn()
  {
    return frameOptions.language == LAN_CN;
  }

  static void GetFontSizeRange(float *minSize, float *maxSize);

  // The configured application font size, clamped to the valid range. Used
  // for trace-area text so it honours the user's font-size setting.
  float GetTraceFontSize();

  bool IsSystemStyle() const { return frameOptions.style == THEME_STYLE_SYSTEM; }
  bool IsDarkStyle();
  void ApplyTheme(bool applyStyleSheet = true);

  QColor GetStyleColor();
  // The waveform canvas: the theme's surface, or the palette's Base in the
  // System theme (the viewport paints with QPalette::Base).
  QColor GetCanvasColor();

public:
  AppOptions    appOptions;
  UserHistory   userHistory;
  FrameOptions  frameOptions;
};
