#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_AIRCRAFT 200

typedef struct
{
    char icao24[12];
    char callsign[16];
    char originCountry[64];

    int category;

    float longitude;
    float latitude;

    float altitude;
    float velocity;
    float heading;

    bool valid;

    float predictedLat;
    float predictedLon;

    uint32_t lastUpdateMs;

    char labelFlight[16];   /* e.g. "LH 638" */
    char labelType[12];     /* e.g. "A321"  */

} Aircraft;

extern Aircraft gAircraft[MAX_AIRCRAFT];
extern int gAircraftCount;

bool OpenSky_Init(void);
bool OpenSky_HasCredentials(void);

bool OpenSky_GetAircraftJson(
    float minLat,
    float maxLat,
    float minLon,
    float maxLon,
    char *buffer,
    size_t bufferSize);

/* replace the displayed aircraft list with the last parsed one (LVGL lock held) */
void OpenSky_CommitParsed(void);

bool OpenSky_ParseAircraft(
    const char *json);