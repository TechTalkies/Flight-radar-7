#pragma once

#include "opensky_client.h"
#include "ui.h"

extern int selectedAircraft;
extern char selectedIcao24[16];

Aircraft *Radar_GetSelectedAircraft(void);

bool Radar_ReconcileSelection(void);
bool Radar_IsVisible(int index);
void Radar_SelectStep(int dir);

void Radar_Init(void);

void Radar_SetCenter(
    float lat,
    float lon,
    float radiusKm);

void Radar_Refresh(void);

void Radar_AttachToObject(
    lv_obj_t *obj);

void Radar_SweepTick(void);

void Radar_PredictAircraft(void);
extern bool showAircraftLabels;
/* 0 = flight number, 1 = aircraft type */
extern int radarLabelMode;   /* 0 = flight number, 1 = type, 2 = off */
extern bool radarSweepEnabled;

/* number of aircraft inside the radar circle */
int Radar_VisibleCount(void);

/* select the visible aircraft closest to a touch point (screen coords) */
bool Radar_SelectAt(lv_coord_t x, lv_coord_t y);
