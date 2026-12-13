#pragma once

/* Places drawn on the radar map.
   rank 1 = always (large radius), 2 = medium radius, 3 = small radius only */

typedef struct
{
    const char *name;
    float lat;
    float lon;
    unsigned char rank;
    unsigned char airport; /* 1 = airport (name is the IATA code) */
} Place;

extern const Place gPlaces[];
extern const int gPlaceCount;
