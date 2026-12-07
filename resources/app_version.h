#pragma once
// Single source of truth for the application version (used by resources/app.rc
// VERSIONINFO, the title bar, and the software self-updater).

// Numeric id Windows' version APIs look for (winver.h's value, defined here so the RC
// file needs no SDK include).
#define VS_VERSION_INFO 1

#define APP_VERSION_MAJOR 1
#define APP_VERSION_MINOR 1
#define APP_VERSION_PATCH 4
#define APP_VERSION_STRING "1.1.4"
#define APP_VERSION_W L"1.1.4"
