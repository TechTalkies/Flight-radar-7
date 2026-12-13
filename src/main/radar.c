#include "radar.h"
#include "main.h"
#include "places.h"
#include "esp_heap_caps.h"
#include "extras.h"

/* English names for places shown with their German name */
static const char *const placeEn[][2] = {
    {"Muenchen", "Munich"}, {"Nuernberg", "Nuremberg"}, {"Zuerich", "Zurich"},
    {"Wien", "Vienna"}, {"Prag", "Prague"}, {"Wuerzburg", "Wurzburg"},
    {"Bozen", "Bolzano"}, {"Mailand", "Milan"}, {"Venedig", "Venice"},
    {"Bad Toelz", "Bad Tolz"}, {"Fuerstenfeldbruck", "Furstenfeldbruck"},
    {"Altoetting", "Altotting"}, {"Muehldorf", "Muhldorf"}, {"Eichstaett", "Eichstatt"},
    {"Donauwoerth", "Donauworth"}, {"Woergl", "Worgl"}, {"Graefelfing", "Grafelfing"},
};

static const char *PlaceName(const Place *p)
{
    if (Extras_IsGerman() || p->airport)
        return p->name;
    for (size_t i = 0; i < sizeof(placeEn) / sizeof(placeEn[0]); i++)
        if (strcmp(p->name, placeEn[i][0]) == 0)
            return placeEn[i][1];
    return p->name;
}

#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static lv_obj_t *radarObject = NULL;

static float radarCenterLat = 12.9716f;
static float radarCenterLon = 77.5946f;
static float radarRadiusKm = 100.0f;

static float sweepAngle = 0.0f;

bool showAircraftLabels = true;
int radarLabelMode = 0;
bool radarSweepEnabled = true;

char selectedIcao24[16] = "";

int selectedAircraft = -1;

/* distance of an aircraft from the radar centre in km */
static float DistanceKm(const Aircraft *a)
{
    float kmPerDegLon =
        111.0f * cosf(radarCenterLat * 0.0174532925f);
    float east = (a->predictedLon - radarCenterLon) * kmPerDegLon;
    float north = (a->predictedLat - radarCenterLat) * 111.0f;
    return sqrtf(east * east + north * north);
}

bool Radar_IsVisible(int index)
{
    if (index < 0 || index >= gAircraftCount)
        return false;
    Aircraft *a = &gAircraft[index];
    return a->valid && DistanceKm(a) <= radarRadiusKm;
}

int Radar_VisibleCount(void)
{
    int n = 0;
    for (int i = 0; i < gAircraftCount; i++)
        if (Radar_IsVisible(i))
            n++;
    return n;
}

static int NearestToCentre(void)
{
    int best = -1;
    float bestDist = 1e9f;
    for (int i = 0; i < gAircraftCount; i++)
    {
        if (!Radar_IsVisible(i))
            continue;
        float d = DistanceKm(&gAircraft[i]);
        if (d < bestDist)
        {
            bestDist = d;
            best = i;
        }
    }
    return best;
}

/* Keeps the selection valid. The selected aircraft stays selected as long
   as it is inside the radar circle. Otherwise the aircraft closest to the
   centre is selected. Returns true if the selected aircraft changed. */
bool Radar_ReconcileSelection(void)
{
    char before[16];
    strcpy(before, selectedIcao24);

    int found = -1;
    if (selectedIcao24[0])
    {
        for (int i = 0; i < gAircraftCount; i++)
        {
            if (strcmp(gAircraft[i].icao24, selectedIcao24) == 0)
            {
                found = i;
                break;
            }
        }
    }

    if (found < 0 || !Radar_IsVisible(found))
        found = NearestToCentre();

    selectedAircraft = found;

    if (found >= 0)
        strcpy(selectedIcao24, gAircraft[found].icao24);
    else
        selectedIcao24[0] = '\0';

    return strcmp(before, selectedIcao24) != 0;
}

/* step through the visible aircraft (dir = +1 / -1) */
void Radar_SelectStep(int dir)
{
    if (gAircraftCount <= 0)
        return;

    int start = selectedAircraft;
    if (start < 0 || start >= gAircraftCount)
        start = (dir > 0) ? -1 : 0;

    int i = start;
    for (int n = 0; n < gAircraftCount; n++)
    {
        i = (i + dir + gAircraftCount) % gAircraftCount;
        if (Radar_IsVisible(i))
        {
            selectedAircraft = i;
            strcpy(selectedIcao24, gAircraft[i].icao24);
            return;
        }
    }
}

Aircraft *Radar_GetSelectedAircraft(void)
{
    if (selectedAircraft < 0 ||
        selectedAircraft >= gAircraftCount)
    {
        return NULL;
    }

    return &gAircraft[selectedAircraft];
}

void Radar_PredictAircraft(void)
{
    for (int i = 0;
         i < gAircraftCount;
         i++)
    {
        Aircraft *a =
            &gAircraft[i];

        if (!a->valid)
            continue;

        uint32_t now =
            xTaskGetTickCount() *
            portTICK_PERIOD_MS;

        float dt =
            (now - a->lastUpdateMs) /
            1000.0f;

        a->lastUpdateMs = now;

        float speedKmh =
            a->velocity * 3.6f;

        float distanceKm =
            speedKmh * dt / 3600.0f;

        float headingRad =
            a->heading *
            0.0174532925f;

        float northKm =
            cosf(headingRad) *
            distanceKm;

        float eastKm =
            sinf(headingRad) *
            distanceKm;

        a->predictedLat +=
            northKm / 111.0f;

        float lonScale =
            111.0f *
            cosf(
                a->predictedLat *
                0.0174532925f);

        if (lonScale > 0.001f)
        {
            a->predictedLon +=
                eastKm / lonScale;
        }
    }
}

void Radar_SweepTick(void)
{
    /* animation switched off: no redraw every frame (saves a lot of CPU) */
    if (!radarSweepEnabled)
        return;

    sweepAngle += 4.0f;

    if (sweepAngle >= 360.0f)
    {
        sweepAngle -= 360.0f;
    }

    if (radarObject)
    {
        lv_obj_invalidate(
            radarObject);
    }
}

static bool AircraftToRadar(
    Aircraft *a,
    int radiusPixels,
    int *x,
    int *y)
{
    float dx =
        a->predictedLon -
        radarCenterLon;

    float dy =
        a->predictedLat -
        radarCenterLat;

    float kmPerDegLat =
        111.0f;

    float kmPerDegLon =
        111.0f *
        cosf(
            radarCenterLat *
            3.14159265f /
            180.0f);

    float eastKm =
        dx * kmPerDegLon;

    float northKm =
        dy * kmPerDegLat;

    float distance =
        sqrtf(
            eastKm * eastKm +
            northKm * northKm);

    if (distance > radarRadiusKm)
    {
        return false;
    }

    *x =
        (int)((eastKm / radarRadiusKm) *
              radiusPixels);

    *y =
        (int)((-northKm / radarRadiusKm) *
              radiusPixels);

    return true;
}

/* top view of an aircraft, nose pointing in flight direction.
   Built from convex parts (lv_draw_polygon only supports convex shapes). */
static void DrawAircraft(
    lv_draw_ctx_t *draw_ctx,
    int x,
    int y,
    float heading,
    bool selected)
{
    /* nose up, y down, units in pixels for the normal size */
    static const float fuselage[] = {0, -9, 1.5f, -6, 1.5f, 6.5f, 0, 8.5f, -1.5f, 6.5f, -1.5f, -6};
    static const float wingR[] = {1.2f, -2.5f, 9, 2.5f, 9, 4, 1.2f, 1.2f};
    static const float wingL[] = {-1.2f, -2.5f, -1.2f, 1.2f, -9, 4, -9, 2.5f};
    static const float tail[] = {0, 4.5f, 3.8f, 7.8f, 3.8f, 9, -3.8f, 9, -3.8f, 7.8f};

    static const struct
    {
        const float *p;
        int n;
    } parts[] = {
        {wingR, 4}, {wingL, 4}, {tail, 5}, {fuselage, 6}};

    float h = heading * 0.0174532925f;
    float c = cosf(h), sn = sinf(h);
    float scale = selected ? 1.35f : 1.0f;

    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = selected ? lv_palette_main(LV_PALETTE_YELLOW) : lv_color_white();
    dsc.bg_opa = LV_OPA_COVER;

    for (size_t k = 0; k < sizeof(parts) / sizeof(parts[0]); k++)
    {
        lv_point_t pts[6];
        for (int i = 0; i < parts[k].n; i++)
        {
            float px = parts[k].p[i * 2] * scale;
            float py = parts[k].p[i * 2 + 1] * scale;
            pts[i].x = x + (lv_coord_t)lroundf(px * c - py * sn);
            pts[i].y = y + (lv_coord_t)lroundf(px * sn + py * c);
        }
        lv_draw_polygon(draw_ctx, &dsc, pts, parts[k].n);
    }
}

/* ---------------- touch: select the aircraft that was tapped ---------------- */

bool Radar_SelectAt(lv_coord_t tx, lv_coord_t ty)
{
    if (!radarObject)
        return false;

    lv_area_t area;
    lv_obj_get_content_coords(radarObject, &area);
    int width = area.x2 - area.x1;
    int height = area.y2 - area.y1;
    int cx = area.x1 + width / 2;
    int cy = area.y1 + height / 2;
    int radius = LV_MIN(width, height) / 2;

    int best = -1;
    int bestD2 = 30 * 30; /* finger tolerance: 30 px */

    for (int i = 0; i < gAircraftCount; i++)
    {
        if (!Radar_IsVisible(i))
            continue;
        int px, py;
        if (!AircraftToRadar(&gAircraft[i], radius, &px, &py))
            continue;
        int dx = cx + px - tx;
        int dy = cy + py - ty;
        int d2 = dx * dx + dy * dy;
        if (d2 < bestD2)
        {
            bestD2 = d2;
            best = i;
        }
    }

    if (best < 0)
        return false;

    selectedAircraft = best;
    strcpy(selectedIcao24, gAircraft[best].icao24);
    return true;
}

/* ---------------- background map: towns and airports ---------------- */

#define MAX_PLACE_LABELS 24

static bool Overlaps(const lv_area_t *a, const lv_area_t *list, int n)
{
    for (int i = 0; i < n; i++)
    {
        if (a->x1 <= list[i].x2 && a->x2 >= list[i].x1 &&
            a->y1 <= list[i].y2 && a->y2 >= list[i].y1)
            return true;
    }
    return false;
}

static void DrawPlaces(lv_draw_ctx_t *draw_ctx, lv_obj_t *canvas, int cx, int cy, int radius)
{
    /* the larger the radius, the fewer (only the important) places */
    int maxRank = (radarRadiusKm <= 35.0f) ? 3 : (radarRadiusKm <= 120.0f) ? 2 : 1;
    int maxLabels = (radarRadiusKm <= 35.0f) ? 24 : (radarRadiusKm <= 120.0f) ? 16 : 20;

    float kmPerDegLon = 111.0f * cosf(radarCenterLat * 0.0174532925f);

    lv_area_t used[MAX_PLACE_LABELS];
    int usedCount = 0;

    lv_draw_label_dsc_t ld;
    lv_draw_label_dsc_init(&ld);
    ld.font = &lv_font_montserrat_12;

    lv_draw_rect_dsc_t rd;
    lv_draw_rect_dsc_init(&rd);

    /* important places first: rank 1 airports, rank 1 towns, rank 2 ... */
    for (int rank = 1; rank <= maxRank; rank++)
    {
        for (int pass = 0; pass < 2; pass++)
        {
            for (int i = 0; i < gPlaceCount && usedCount < maxLabels; i++)
            {
                const Place *p = &gPlaces[i];
                if (p->rank != rank || p->airport != (pass == 0))
                    continue;

                float east = (p->lon - radarCenterLon) * kmPerDegLon;
                float north = (p->lat - radarCenterLat) * 111.0f;
                float d = sqrtf(east * east + north * north);
                if (d > radarRadiusKm * 0.95f)
                    continue;

                int x = cx + (int)(east / radarRadiusKm * radius);
                int y = cy - (int)(north / radarRadiusKm * radius);

                lv_point_t sz;
                lv_txt_get_size(&sz, PlaceName(p), ld.font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);

                /* right half: name on the left side of the dot */
                bool leftSide = (x - cx) > radius / 2;
                lv_area_t box = leftSide
                                    ? (lv_area_t){x - 6 - sz.x, y - 7, x + 3, y + 7}
                                    : (lv_area_t){x - 3, y - 7, x + 6 + sz.x, y + 7};
                if (Overlaps(&box, used, usedCount))
                    continue;
                used[usedCount++] = box;

                lv_area_t mark = {x - 2, y - 2, x + 2, y + 2};

                if (p->airport)
                {
                    /* small square outline, muted amber */
                    rd.bg_opa = LV_OPA_TRANSP;
                    rd.border_color = lv_color_hex(0x7A6A3C);
                    rd.border_width = 1;
                    rd.border_opa = LV_OPA_COVER;
                    rd.radius = 0;
                    ld.color = lv_color_hex(0x7A6A3C);
                }
                else
                {
                    /* small dot, muted grey */
                    rd.bg_opa = LV_OPA_COVER;
                    rd.bg_color = lv_color_hex(0x4E546C);
                    rd.border_width = 0;
                    rd.radius = 2;
                    ld.color = lv_color_hex(0x4E546C);
                    mark.x1 += 1; mark.y1 += 1; mark.x2 -= 1; mark.y2 -= 1;
                }
                lv_area_t ta = leftSide
                                   ? (lv_area_t){x - 5 - sz.x, y - 7, x - 5, y + 8}
                                   : (lv_area_t){x + 5, y - 7, x + 5 + sz.x, y + 8};

                if (canvas)
                {
                    lv_canvas_draw_rect(canvas, mark.x1, mark.y1,
                                        mark.x2 - mark.x1 + 1, mark.y2 - mark.y1 + 1, &rd);
                    lv_canvas_draw_text(canvas, ta.x1, ta.y1, sz.x + 2, &ld, PlaceName(p));
                }
                else
                {
                    lv_draw_rect(draw_ctx, &rd, &mark);
                    lv_draw_label(draw_ctx, &ld, &ta, PlaceName(p), NULL);
                }
            }
        }
    }
}

/* ---------------- performance: cached background ----------------
   Rings, towns and airports only change with centre / range / size,
   so they are drawn once into a buffer and copied every frame. */

static lv_obj_t *bgCanvas = NULL;
static lv_color_t *bgBuf = NULL;
static lv_img_dsc_t bgDsc;
static int bgW = 0, bgH = 0;
static float bgLat = 999, bgLon = 999, bgRange = -1;
static int bgLang = -1;

static lv_color_t RadarBgColor(void)
{
    /* first opaque background behind the radar object */
    for (lv_obj_t *o = radarObject; o; o = lv_obj_get_parent(o))
    {
        if (lv_obj_get_style_bg_opa(o, LV_PART_MAIN) >= LV_OPA_COVER)
            return lv_obj_get_style_bg_color(o, LV_PART_MAIN);
    }
    return lv_color_black();
}

static void DrawRings(lv_draw_ctx_t *draw_ctx, lv_obj_t *canvas, int cx, int cy, int radius)
{
    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.color = lv_palette_darken(LV_PALETTE_GREEN, 3);
    arc.width = 2;
    arc.opa = 150;

    int r[3] = {radius, radius * 2 / 3, radius / 3};
    for (int i = 0; i < 3; i++)
    {
        if (canvas)
        {
            lv_canvas_draw_arc(canvas, cx, cy, r[i], 0, 360, &arc);
        }
        else
        {
            lv_point_t c = {.x = cx, .y = cy};
            lv_draw_arc(draw_ctx, &arc, &c, r[i], 0, 360);
        }
    }
}

/* returns true if the cached background is valid for this size */
static bool EnsureBackground(int w, int h, int cx, int cy, int radius)
{
    int lang = Extras_IsGerman() ? 1 : 0;

    if (bgBuf && w == bgW && h == bgH &&
        bgLat == radarCenterLat && bgLon == radarCenterLon &&
        bgRange == radarRadiusKm && bgLang == lang)
        return true;

    if (!bgBuf || w != bgW || h != bgH)
    {
        free(bgBuf);
        bgBuf = heap_caps_malloc((size_t)w * h * sizeof(lv_color_t), MALLOC_CAP_SPIRAM);
        if (!bgBuf)
            return false;
        bgW = w;
        bgH = h;
    }

    if (!bgCanvas)
    {
        bgCanvas = lv_canvas_create(lv_layer_sys());
        lv_obj_add_flag(bgCanvas, LV_OBJ_FLAG_HIDDEN);
    }

    lv_canvas_set_buffer(bgCanvas, bgBuf, w, h, LV_IMG_CF_TRUE_COLOR);
    lv_canvas_fill_bg(bgCanvas, RadarBgColor(), LV_OPA_COVER);
    DrawRings(NULL, bgCanvas, cx, cy, radius);
    DrawPlaces(NULL, bgCanvas, cx, cy, radius);

    memset(&bgDsc, 0, sizeof(bgDsc));
    bgDsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    bgDsc.header.w = w;
    bgDsc.header.h = h;
    bgDsc.data_size = (uint32_t)w * h * sizeof(lv_color_t);
    bgDsc.data = (const uint8_t *)bgBuf;

    bgLat = radarCenterLat;
    bgLon = radarCenterLon;
    bgRange = radarRadiusKm;
    bgLang = lang;
    return true;
}

/* ---------------- performance: pre-rendered aircraft symbols ----------------
   36 directions (10 degrees each) x 2 sizes, RGB565 + alpha, copied each frame. */

#define SPRITE_DIRS 36

typedef struct
{
    lv_img_dsc_t dsc[SPRITE_DIRS];
    uint8_t *data;
    int size;
} SpriteSet;

static SpriteSet spritesNormal, spritesSelected;

static bool InsideConvex(const float *p, int n, float x, float y)
{
    /* points are given in a consistent winding order: test all edges */
    int sign = 0;
    for (int i = 0; i < n; i++)
    {
        float ax = p[i * 2], ay = p[i * 2 + 1];
        float bx = p[((i + 1) % n) * 2], by = p[((i + 1) % n) * 2 + 1];
        float cr = (bx - ax) * (y - ay) - (by - ay) * (x - ax);
        int sg = (cr > 0) - (cr < 0);
        if (sg == 0)
            continue;
        if (sign == 0)
            sign = sg;
        else if (sg != sign)
            return false;
    }
    return true;
}

static void BuildSprites(SpriteSet *set, float scale, lv_color_t color)
{
    static const float fuselage[] = {0, -9, 1.5f, -6, 1.5f, 6.5f, 0, 8.5f, -1.5f, 6.5f, -1.5f, -6};
    static const float wingR[] = {1.2f, -2.5f, 9, 2.5f, 9, 4, 1.2f, 1.2f};
    static const float wingL[] = {-1.2f, -2.5f, -1.2f, 1.2f, -9, 4, -9, 2.5f};
    static const float tail[] = {0, 4.5f, 3.8f, 7.8f, 3.8f, 9, -3.8f, 9, -3.8f, 7.8f};
    static const struct
    {
        const float *p;
        int n;
    } parts[] = {{fuselage, 6}, {wingR, 4}, {wingL, 4}, {tail, 5}};

    int size = (int)(10.5f * scale) * 2 + 1;
    int half = size / 2;
    set->size = size;
    set->data = heap_caps_calloc(SPRITE_DIRS, (size_t)size * size * 3, MALLOC_CAP_SPIRAM);
    if (!set->data)
        return;

    for (int d = 0; d < SPRITE_DIRS; d++)
    {
        float h = d * 10.0f * 0.0174532925f;
        float c = cosf(h), sn = sinf(h);
        uint8_t *px = set->data + (size_t)d * size * size * 3;

        for (int y = 0; y < size; y++)
        {
            for (int x = 0; x < size; x++)
            {
                /* 4x4 supersampling for smooth edges */
                int hits = 0;
                for (int sy = 0; sy < 4; sy++)
                {
                    for (int sx = 0; sx < 4; sx++)
                    {
                        float fx = x - half + (sx + 0.5f) / 4.0f - 0.5f;
                        float fy = y - half + (sy + 0.5f) / 4.0f - 0.5f;
                        /* rotate back into the nose-up model */
                        float mx = (fx * c + fy * sn) / scale;
                        float my = (-fx * sn + fy * c) / scale;
                        for (size_t k = 0; k < sizeof(parts) / sizeof(parts[0]); k++)
                        {
                            if (InsideConvex(parts[k].p, parts[k].n, mx, my))
                            {
                                hits++;
                                break;
                            }
                        }
                    }
                }
                uint8_t *o = px + ((size_t)y * size + x) * 3;
                o[0] = color.full & 0xFF;
                o[1] = color.full >> 8;
                o[2] = (uint8_t)(hits * 255 / 16);
            }
        }

        lv_img_dsc_t *dsc = &set->dsc[d];
        memset(dsc, 0, sizeof(*dsc));
        dsc->header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA;
        dsc->header.w = size;
        dsc->header.h = size;
        dsc->data_size = (uint32_t)size * size * 3;
        dsc->data = px;
    }
}

static void DrawAircraftSprite(lv_draw_ctx_t *draw_ctx, int x, int y, float heading, bool selected)
{
    SpriteSet *set = selected ? &spritesSelected : &spritesNormal;

    if (!set->data)
        BuildSprites(set, selected ? 1.35f : 1.0f,
                     selected ? lv_palette_main(LV_PALETTE_YELLOW) : lv_color_white());

    if (!set->data)
    {
        DrawAircraft(draw_ctx, x, y, heading, selected); /* fallback */
        return;
    }

    int d = (int)lroundf(heading / 10.0f);
    d = ((d % SPRITE_DIRS) + SPRITE_DIRS) % SPRITE_DIRS;

    int half = set->size / 2;
    lv_area_t a = {x - half, y - half, x - half + set->size - 1, y - half + set->size - 1};
    lv_draw_img_dsc_t id;
    lv_draw_img_dsc_init(&id);
    lv_draw_img(draw_ctx, &id, &a, &set->dsc[d]);
}

static void radar_draw_cb(
    lv_event_t *e)
{
    lv_obj_t *obj =
        lv_event_get_target(e);

    lv_draw_ctx_t *draw_ctx =
        lv_event_get_draw_ctx(e);

    lv_area_t area;

    lv_obj_get_content_coords(
        obj,
        &area);

    int width =
        area.x2 - area.x1;

    int height =
        area.y2 - area.y1;

    int cx =
        area.x1 + width / 2;

    int cy =
        area.y1 + height / 2;

    int radius =
        LV_MIN(
            width,
            height) /
        2;

    /* rings + towns/airports: cached image, redrawn only on changes */
    {
        int bw = area.x2 - area.x1 + 1;
        int bh = area.y2 - area.y1 + 1;
        if (EnsureBackground(bw, bh, cx - area.x1, cy - area.y1, radius))
        {
            lv_draw_img_dsc_t id;
            lv_draw_img_dsc_init(&id);
            lv_area_t ba = {area.x1, area.y1, area.x1 + bw - 1, area.y1 + bh - 1};
            lv_draw_img(draw_ctx, &id, &ba, &bgDsc);
        }
        else
        {
            DrawRings(draw_ctx, NULL, cx, cy, radius);
            DrawPlaces(draw_ctx, NULL, cx, cy, radius);
        }
    }

    lv_draw_line_dsc_t line;

    lv_draw_line_dsc_init(
        &line);

    line.color =
        lv_palette_main(
            LV_PALETTE_GREEN);

    line.width = 2;

    for (int i = 0; i < (radarSweepEnabled ? 8 : 0); i++)
    {
        float angle =
            sweepAngle -
            (i * 6);

        while (angle < 0)
        {
            angle += 360;
        }

        float rad =
            angle *
            0.0174532925f;

        int x2 =
            cx +
            (int)(cosf(rad) * radius);

        int y2 =
            cy -
            (int)(sinf(rad) * radius);

        lv_draw_line_dsc_t d;

        lv_draw_line_dsc_init(
            &d);

        d.color =
            lv_palette_darken(
                LV_PALETTE_GREEN,
                3);

        d.width = 1;

        d.opa =
            110 -
            (i * 12);

        lv_point_t p1 =
            {
                .x = cx,
                .y = cy};

        lv_point_t p2 =
            {
                .x = x2,
                .y = y2};

        lv_draw_line(
            draw_ctx,
            &d,
            &p1,
            &p2);
    }

    for (int i = 0;
         i < gAircraftCount;
         i++)
    {
        Aircraft *a =
            &gAircraft[i];

        if (!a->valid)
        {
            continue;
        }

        int px;
        int py;

        if (!AircraftToRadar(
                a,
                radius,
                &px,
                &py))
        {
            continue;
        }

        lv_draw_rect_dsc_t dot;

        lv_draw_rect_dsc_init(
            &dot);

        dot.bg_color =
            lv_color_white();

        dot.radius = 0;

        DrawAircraftSprite(
            draw_ctx,
            cx + px,
            cy + py,
            a->heading,
            i == selectedAircraft);

        const char *labelText =
            radarLabelMode ? a->labelType : a->labelFlight;

        if (!labelText[0])
            labelText = a->callsign;

        if (showAircraftLabels && radarLabelMode != 2 && labelText[0])
        {
            lv_draw_label_dsc_t label;

            lv_draw_label_dsc_init(&label);

            /* white, the selected aircraft in yellow */
            label.color =
                (i == selectedAircraft)
                    ? lv_palette_main(LV_PALETTE_YELLOW)
                    : lv_color_white();

            label.font =
                &lv_font_montserrat_12;

            lv_area_t txt_area =
                {
                    .x1 = cx + px + 14,
                    .y1 = cy + py - 8,
                    .x2 = cx + px + 90,
                    .y2 = cy + py + 8};

            /* near the right edge: put the name on the left side */
            if (px > radius / 2)
            {
                txt_area.x2 = cx + px - 14;
                txt_area.x1 = txt_area.x2 - 80;
                label.align = LV_TEXT_ALIGN_RIGHT;
            }

            lv_draw_label(
                draw_ctx,
                &label,
                &txt_area,
                labelText,
                NULL);
        }
    }
}

void Radar_AttachToObject(
    lv_obj_t *obj)
{
    radarObject = obj;

    lv_obj_add_event_cb(
        radarObject,
        radar_draw_cb,
        LV_EVENT_DRAW_MAIN,
        NULL);
}

void Radar_SetCenter(
    float lat,
    float lon,
    float radiusKm)
{
    radarCenterLat = lat;
    radarCenterLon = lon;
    radarRadiusKm = radiusKm;
}

void Radar_Refresh(void)
{
    if (radarObject)
    {
        lv_obj_invalidate(
            radarObject);
    }
}