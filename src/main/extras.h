#pragma once

#include <stdbool.h>
#include "lvgl.h"

/* Shared lock so only one HTTPS request runs at a time */
void Net_Lock(void);
void Net_Unlock(void);

/* Build the customised UI (call once after ui_init, with the LVGL lock held) */
void Extras_InitUI(void);

/* Start background tasks (flight info lookup) */
void Extras_Start(void);

/* Called from UpdateSelectedAircraftUI (LVGL lock held) */
void Extras_ShowAircraft(const char *icao24,
                         const char *callsign,
                         float altitudeM,
                         float velocityMs);
void Extras_ClearAircraft(void);

/* Update radius text under the radar and in the settings (LVGL lock held) */
void Extras_UpdateRangeUI(float rangeKm);

/* Update the position text in the settings (LVGL lock held) */
void Extras_UpdatePositionUI(float lat, float lon);

/* Determine the position from the WiFi network (runs in background) */
void Extras_LocateViaWifi(void);

/* Show a full-screen message (e.g. during firmware update). NULL hides it. */
void Extras_ShowOverlay(const char *text);

const char *Extras_Version(void);

/* fill the radar labels of all aircraft (LVGL lock held) */
void Extras_FillLabels(void);

/* language: English (default) or German */
bool Extras_IsGerman(void);
#define TR(de, en) (Extras_IsGerman() ? (de) : (en))

/* language + home position from NVS (called by Extras_InitUI) */
void Extras_LoadSettings(void);
float Extras_HomeLat(void);
float Extras_HomeLon(void);

/* "Save" in the coordinate dialog */
void Extras_CoordSave(float lat, float lon);

/* name shown under the title ("by <name>"), set on the web page */
const char *Extras_GetOwner(void);
void Extras_SetOwner(const char *name);
