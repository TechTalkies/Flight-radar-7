void UpdateSelectedAircraftUI(void);

float GetRadarLat(void);
float GetRadarLon(void);
float GetRadarRange(void);

void SetRadarRangeOnly(float rangeKm);

void SetRadarSettings(
    float lat,
    float lon,
    float rangeKm);

void SaveRadarSettings(
    float lat,
    float lon,
    float rangeKm);