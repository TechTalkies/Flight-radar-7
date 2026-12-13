/*
 * Community extensions:
 *  - flight details (airline, flight number, type, registration, route) via adsbdb.com
 *  - settings screen: radar range, position (home / manual / WiFi), language
 *  - WiFi based positioning (beaconDB), aircraft photos, firmware update via browser
 */

#include "extras.h"

#include <string.h>
#include <stdio.h>
#include <ctype.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_wifi.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "cJSON.h"
#include "esp_system.h"
#include "src/extra/libs/sjpg/tjpgd.h"
#include "nvs.h"

#include "ui.h"
#include "lvgl_port.h"
#include "main.h"
#include "radar.h"

static const char *TAG = "EXTRAS";

/* ------------------------------------------------------------------ */
/* Network lock                                                         */
/* ------------------------------------------------------------------ */

static SemaphoreHandle_t netMutex = NULL;

static void EnsureNetMutex(void)
{
    if (!netMutex)
        netMutex = xSemaphoreCreateMutex();
}

void Net_Lock(void)
{
    EnsureNetMutex();
    xSemaphoreTake(netMutex, portMAX_DELAY);
}

void Net_Unlock(void)
{
    if (netMutex)
        xSemaphoreGive(netMutex);
}

/* ---------------- language and home position ---------------- */

static int gLang = 0;                 /* 0 = English, 1 = Deutsch */
static float homeLat = 48.3538f;      /* default: Munich Airport */
static float homeLon = 11.7861f;

static void Trim(char *s);

static char ownerName[32] = "";    /* shown as "by <name>", empty = Tech Talkies */

static void ApplyOwnerLabel(void)
{
    if (!ui_Label22)
        return;
    char buf[48];
    snprintf(buf, sizeof(buf), "by %s", ownerName[0] ? ownerName : "Tech Talkies");
    lv_label_set_text(ui_Label22, buf);
}

const char *Extras_GetOwner(void)
{
    return ownerName;
}

/* called from the web page (any task): store and show the name */
void Extras_SetOwner(const char *name)
{
    char clean[32];
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p && o < sizeof(clean) - 1; p++)
    {
        /* printable ASCII only, nothing that could break the web page */
        if (*p >= 0x20 && *p < 0x7F && *p != '<' && *p != '>' && *p != '"' &&
            *p != '\'' && *p != '&' && *p != '\\')
            clean[o++] = *p;
    }
    clean[o] = 0;
    Trim(clean);

    snprintf(ownerName, sizeof(ownerName), "%s", clean);

    nvs_handle_t h;
    if (nvs_open("radar", NVS_READWRITE, &h) == ESP_OK)
    {
        nvs_set_str(h, "owner", ownerName);
        nvs_commit(h);
        nvs_close(h);
    }

    if (lvgl_port_lock(1000))
    {
        ApplyOwnerLabel();
        lvgl_port_unlock();
    }
}

bool Extras_IsGerman(void)
{
    return gLang == 1;
}

float Extras_HomeLat(void) { return homeLat; }
float Extras_HomeLon(void) { return homeLon; }

void Extras_LoadSettings(void)
{
    nvs_handle_t h;
    if (nvs_open("radar", NVS_READONLY, &h) == ESP_OK)
    {
        uint8_t v = 0;
        if (nvs_get_u8(h, "lang", &v) == ESP_OK)
            gLang = v ? 1 : 0;
        size_t ol = sizeof(ownerName);
        if (nvs_get_str(h, "owner", ownerName, &ol) != ESP_OK)
            ownerName[0] = 0;
        float a, b;
        size_t l1 = sizeof(a), l2 = sizeof(b);
        if (nvs_get_blob(h, "homelat", &a, &l1) == ESP_OK &&
            nvs_get_blob(h, "homelon", &b, &l2) == ESP_OK)
        {
            homeLat = a;
            homeLon = b;
        }
        nvs_close(h);
    }
}

static void SaveLanguage(int lang)
{
    nvs_handle_t h;
    if (nvs_open("radar", NVS_READWRITE, &h) == ESP_OK)
    {
        nvs_set_u8(h, "lang", (uint8_t)lang);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void SaveHome(float lat, float lon)
{
    homeLat = lat;
    homeLon = lon;
    nvs_handle_t h;
    if (nvs_open("radar", NVS_READWRITE, &h) == ESP_OK)
    {
        nvs_set_blob(h, "homelat", &lat, sizeof(lat));
        nvs_set_blob(h, "homelon", &lon, sizeof(lon));
        nvs_commit(h);
        nvs_close(h);
    }
}

const char *Extras_Version(void)
{
    return esp_app_get_description()->version;
}

/* ------------------------------------------------------------------ */
/* Small HTTP helper                                                    */
/* ------------------------------------------------------------------ */

#define HTTP_BUF_SIZE (24 * 1024)

typedef struct
{
    char *buf;
    int len;
    int cap;
} HttpBuf;

static esp_err_t HttpCollect(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA)
    {
        HttpBuf *b = (HttpBuf *)evt->user_data;
        if (b && b->len + evt->data_len < b->cap)
        {
            memcpy(b->buf + b->len, evt->data, evt->data_len);
            b->len += evt->data_len;
            b->buf[b->len] = 0;
        }
    }
    return ESP_OK;
}

/* Returns HTTP status (or -1). Response in buf, its length in *outLen. */
static int HttpRequestEx(const char *url,
                         const char *postJson,
                         char *buf,
                         int cap,
                         int *outLen);

static int HttpRequest(const char *url,
                       const char *postJson,
                       char *buf,
                       int cap)
{
    return HttpRequestEx(url, postJson, buf, cap, NULL);
}

/* one persistent connection to adsbdb.com: avoids a new TLS handshake
   (expensive) for every aircraft lookup. Used only by the FlightInfo task. */
static esp_http_client_handle_t adsbClient = NULL;

static int AdsbRequest(const char *url, char *buf, int cap)
{
    HttpBuf b = {.buf = buf, .len = 0, .cap = cap};
    buf[0] = 0;

    if (!adsbClient)
    {
        esp_http_client_config_t cfg = {
            .url = url,
            .event_handler = HttpCollect,
            .user_data = &b,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .timeout_ms = 10000,
            .buffer_size = 4096,
            .buffer_size_tx = 1024,
            .keep_alive_enable = true,
            .user_agent = "FlightRadar/3 (ESP32-S3)",
        };
        adsbClient = esp_http_client_init(&cfg);
        if (!adsbClient)
            return -1;
    }
    else
    {
        esp_http_client_set_url(adsbClient, url);
        esp_http_client_set_user_data(adsbClient, &b);
    }

    Net_Lock();
    esp_err_t err = esp_http_client_perform(adsbClient);
    Net_Unlock();

    int status = -1;
    if (err == ESP_OK)
    {
        status = esp_http_client_get_status_code(adsbClient);
    }
    else
    {
        ESP_LOGW(TAG, "adsbdb request failed: %s", esp_err_to_name(err));
        /* start with a fresh connection next time */
        esp_http_client_cleanup(adsbClient);
        adsbClient = NULL;
    }

    if (b.len >= cap - 1)
        status = -2;
    return status;
}

static int HttpRequestEx(const char *url,
                         const char *postJson,
                         char *buf,
                         int cap,
                         int *outLen)
{
    HttpBuf b = {.buf = buf, .len = 0, .cap = cap};
    buf[0] = 0;

    esp_http_client_config_t cfg = {
        .url = url,
        .event_handler = HttpCollect,
        .user_data = &b,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .user_agent = "FlightRadar-by-Finn/1.0 (ESP32-S3)",
    };

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c)
        return -1;

    if (postJson)
    {
        esp_http_client_set_method(c, HTTP_METHOD_POST);
        esp_http_client_set_header(c, "Content-Type", "application/json");
        esp_http_client_set_post_field(c, postJson, strlen(postJson));
    }

    Net_Lock();
    esp_err_t err = esp_http_client_perform(c);
    Net_Unlock();

    int status = -1;
    if (err == ESP_OK)
        status = esp_http_client_get_status_code(c);
    else
        ESP_LOGW(TAG, "HTTP %s failed: %s", url, esp_err_to_name(err));

    esp_http_client_cleanup(c);

    if (outLen)
        *outLen = b.len;
    /* response did not fit into the buffer */
    if (b.len >= cap - 1)
        status = -2;
    return status;
}

/* ------------------------------------------------------------------ */
/* Text helpers: the display fonts only contain ASCII                   */
/* ------------------------------------------------------------------ */

static void ToAscii(const char *in, char *out, size_t outSize)
{
    size_t o = 0;
    const unsigned char *s = (const unsigned char *)in;

    while (*s && o + 3 < outSize)
    {
        unsigned char c = *s;

        if (c < 0x80)
        {
            out[o++] = (char)c;
            s++;
            continue;
        }

        /* two-byte UTF-8: Latin-1 range */
        if ((c & 0xE0) == 0xC0 && s[1])
        {
            unsigned int cp = ((c & 0x1F) << 6) | (s[1] & 0x3F);
            const char *rep = NULL;
            char one[2] = {0, 0};

            switch (cp)
            {
            case 0xE4: rep = "ae"; break;
            case 0xF6: rep = "oe"; break;
            case 0xFC: rep = "ue"; break;
            case 0xC4: rep = "Ae"; break;
            case 0xD6: rep = "Oe"; break;
            case 0xDC: rep = "Ue"; break;
            case 0xDF: rep = "ss"; break;
            default:
                if (cp >= 0xC0 && cp <= 0xC5) one[0] = 'A';
                else if (cp == 0xC7) one[0] = 'C';
                else if (cp >= 0xC8 && cp <= 0xCB) one[0] = 'E';
                else if (cp >= 0xCC && cp <= 0xCF) one[0] = 'I';
                else if (cp == 0xD1) one[0] = 'N';
                else if (cp >= 0xD2 && cp <= 0xD8) one[0] = 'O';
                else if (cp >= 0xD9 && cp <= 0xDB) one[0] = 'U';
                else if (cp >= 0xE0 && cp <= 0xE5) one[0] = 'a';
                else if (cp == 0xE7) one[0] = 'c';
                else if (cp >= 0xE8 && cp <= 0xEB) one[0] = 'e';
                else if (cp >= 0xEC && cp <= 0xEF) one[0] = 'i';
                else if (cp == 0xF1) one[0] = 'n';
                else if (cp >= 0xF2 && cp <= 0xF8) one[0] = 'o';
                else if (cp >= 0xF9 && cp <= 0xFB) one[0] = 'u';
                else if (cp == 0xFD || cp == 0xFF) one[0] = 'y';
                else one[0] = '?';
                rep = one;
                break;
            }

            while (*rep && o + 1 < outSize)
                out[o++] = *rep++;
            s += 2;
            continue;
        }

        /* other multi-byte sequences: skip them */
        s++;
        while ((*s & 0xC0) == 0x80)
            s++;
        out[o++] = '?';
    }

    out[o] = 0;
}

static void Trim(char *s)
{
    int n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1]))
        s[--n] = 0;
    int i = 0;
    while (s[i] && isspace((unsigned char)s[i]))
        i++;
    if (i)
        memmove(s, s + i, strlen(s + i) + 1);
}

static const char *JStr(cJSON *obj, const char *key)
{
    cJSON *it = obj ? cJSON_GetObjectItem(obj, key) : NULL;
    return (cJSON_IsString(it) && it->valuestring) ? it->valuestring : NULL;
}

/* ------------------------------------------------------------------ */
/* Flight info cache + lookup task                                      */
/* ------------------------------------------------------------------ */

typedef enum
{
    FI_EMPTY = 0,
    FI_PENDING,
    FI_DONE,
} FiState;

typedef struct
{
    char icao[12];
    char callsign[16];
    char airline[64];
    char flight[24];
    char type[64];
    char reg[24];
    char from[72];
    char to[72];
    char shortType[8];   /* ICAO type code, e.g. "A321" */
    char photo[160];     /* URL of an aircraft photo (may be empty) */
    bool prio;           /* requested for the selected aircraft */
    FiState state;
    uint32_t lastTryMs;
} FlightInfo;

#define FI_CACHE_SIZE 256

static FlightInfo *fiCache = NULL;
static int fiNext = 0;
static SemaphoreHandle_t fiMutex = NULL;
static TaskHandle_t fiTask = NULL;

static uint32_t NowMs(void)
{
    return xTaskGetTickCount() * portTICK_PERIOD_MS;
}

static FlightInfo *FiFind(const char *icao, const char *cs)
{
    for (int i = 0; i < FI_CACHE_SIZE; i++)
    {
        FlightInfo *f = &fiCache[i];
        if (f->state != FI_EMPTY &&
            strcmp(f->icao, icao) == 0 &&
            strcmp(f->callsign, cs) == 0)
            return f;
    }
    return NULL;
}

static void FormatAirport(cJSON *ap, char *out, size_t size)
{
    out[0] = 0;
    if (!ap || !cJSON_IsObject(ap))
        return;

    const char *iata = JStr(ap, "iata_code");
    const char *icao = JStr(ap, "icao_code");
    const char *city = JStr(ap, "municipality");
    const char *name = JStr(ap, "name");

    const char *code = (iata && iata[0]) ? iata : icao;
    const char *place = (city && city[0]) ? city : name;

    char tmp[160];
    snprintf(tmp, sizeof(tmp), "%s%s%s",
             code ? code : "",
             (code && place) ? " " : "",
             place ? place : "");
    ToAscii(tmp, out, size);
}

/* "LH638" -> "LH 638" (airline code, space, number) */
static void FormatFlightNo(const char *code,
                           const char *airlineCode,
                           char *out,
                           size_t size)
{
    size_t n = 0;

    if (airlineCode && airlineCode[0] &&
        strncmp(code, airlineCode, strlen(airlineCode)) == 0)
    {
        n = strlen(airlineCode);
    }
    else
    {
        /* IATA: 2 characters, ICAO: 3 letters */
        while (code[n] && n < 3 && isalpha((unsigned char)code[n]))
            n++;
        if (n == 3 && strlen(code) > 3 && isdigit((unsigned char)code[2]))
            n = 2;
        if (n < 2)
            n = 2;
    }

    if (n >= strlen(code))
        snprintf(out, size, "%s", code);
    else
        snprintf(out, size, "%.*s %s", (int)n, code, code + n);
}

static void ParseRoute(cJSON *route, FlightInfo *f)
{
    if (!route || !cJSON_IsObject(route))
        return;

    const char *iata = JStr(route, "callsign_iata");
    const char *icao = JStr(route, "callsign_icao");

    cJSON *al = cJSON_GetObjectItem(route, "airline");
    const char *aIata = JStr(al, "iata");
    const char *aIcao = JStr(al, "icao");

    if (iata && iata[0])
        FormatFlightNo(iata, aIata, f->flight, sizeof(f->flight));
    else if (icao && icao[0])
        FormatFlightNo(icao, aIcao, f->flight, sizeof(f->flight));

    cJSON *airline = cJSON_GetObjectItem(route, "airline");
    const char *an = JStr(airline, "name");
    if (an && an[0])
        ToAscii(an, f->airline, sizeof(f->airline));

    FormatAirport(cJSON_GetObjectItem(route, "origin"), f->from, sizeof(f->from));
    FormatAirport(cJSON_GetObjectItem(route, "destination"), f->to, sizeof(f->to));
}

static void ParseAircraft(cJSON *ac, FlightInfo *f)
{
    if (!ac || !cJSON_IsObject(ac))
        return;

    const char *man = JStr(ac, "manufacturer");
    const char *typ = JStr(ac, "type");
    const char *reg = JStr(ac, "registration");
    const char *owner = JStr(ac, "registered_owner");
    const char *icaoType = JStr(ac, "icao_type");
    const char *photo = JStr(ac, "url_photo");

    if (photo && photo[0] && strlen(photo) < sizeof(f->photo))
        strcpy(f->photo, photo);

    if (icaoType && icaoType[0])
        ToAscii(icaoType, f->shortType, sizeof(f->shortType));

    char tmp[160];
    if (typ && typ[0])
    {
        /* avoid "Airbus Airbus A320" */
        if (man && man[0] && strncasecmp(typ, man, strlen(man)) != 0)
            snprintf(tmp, sizeof(tmp), "%s %s", man, typ);
        else
            snprintf(tmp, sizeof(tmp), "%s", typ);
        ToAscii(tmp, f->type, sizeof(f->type));
    }

    if (reg && reg[0])
        ToAscii(reg, f->reg, sizeof(f->reg));

    /* fallback if the route database does not know the airline */
    if (!f->airline[0] && owner && owner[0])
        ToAscii(owner, f->airline, sizeof(f->airline));
}

static void FetchFlightInfo(FlightInfo *res, char *buf)
{
    char url[192];
    cJSON *root;
    int st;

    /* 1) Aircraft + route in one request */
    if (res->callsign[0])
        snprintf(url, sizeof(url),
                 "https://api.adsbdb.com/v0/aircraft/%s?callsign=%s",
                 res->icao, res->callsign);
    else
        snprintf(url, sizeof(url),
                 "https://api.adsbdb.com/v0/aircraft/%s", res->icao);

    st = AdsbRequest(url, buf, HTTP_BUF_SIZE);
    ESP_LOGI(TAG, "adsbdb aircraft %s/%s -> %d", res->icao, res->callsign, st);

    bool haveRoute = false;

    if (st == 200 && (root = cJSON_Parse(buf)) != NULL)
    {
        cJSON *resp = cJSON_GetObjectItem(root, "response");
        ParseAircraft(cJSON_GetObjectItem(resp, "aircraft"), res);
        cJSON *route = cJSON_GetObjectItem(resp, "flightroute");
        if (route && cJSON_IsObject(route))
        {
            ParseRoute(route, res);
            haveRoute = true;
        }
        cJSON_Delete(root);
    }

    /* 2) Aircraft unknown -> try the route alone */
    if (!haveRoute && res->callsign[0])
    {
        snprintf(url, sizeof(url),
                 "https://api.adsbdb.com/v0/callsign/%s", res->callsign);
        st = AdsbRequest(url, buf, HTTP_BUF_SIZE);
        ESP_LOGI(TAG, "adsbdb callsign %s -> %d", res->callsign, st);

        if (st == 200 && (root = cJSON_Parse(buf)) != NULL)
        {
            cJSON *resp = cJSON_GetObjectItem(root, "response");
            ParseRoute(cJSON_GetObjectItem(resp, "flightroute"), res);
            cJSON_Delete(root);
        }
    }

    /* flight number fallback: the callsign itself */
    if (!res->flight[0] && res->callsign[0])
        FormatFlightNo(res->callsign, NULL, res->flight, sizeof(res->flight));
}

static void FlightInfoTask(void *arg)
{
    char *buf = heap_caps_malloc(HTTP_BUF_SIZE, MALLOC_CAP_SPIRAM);
    FlightInfo *work = heap_caps_calloc(1, sizeof(FlightInfo), MALLOC_CAP_SPIRAM);

    if (!buf || !work)
    {
        ESP_LOGE(TAG, "no memory for flight info task");
        vTaskDelete(NULL);
        return;
    }

    while (1)
    {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));

        /* find a pending entry: selected aircraft first, then the rest */
        bool found = false;
        xSemaphoreTake(fiMutex, portMAX_DELAY);
        int pick = -1;
        for (int k = 0; k < FI_CACHE_SIZE; k++)
        {
            int i = (fiNext - 1 - k + FI_CACHE_SIZE) % FI_CACHE_SIZE;
            if (fiCache[i].state == FI_PENDING)
            {
                if (fiCache[i].prio)
                {
                    pick = i;
                    break;
                }
                if (pick < 0)
                    pick = i;
            }
        }
        if (pick >= 0)
        {
            memset(work, 0, sizeof(*work));
            strcpy(work->icao, fiCache[pick].icao);
            strcpy(work->callsign, fiCache[pick].callsign);
            found = true;
        }
        xSemaphoreGive(fiMutex);

        if (!found)
            continue;

        FetchFlightInfo(work, buf);

        xSemaphoreTake(fiMutex, portMAX_DELAY);
        FlightInfo *f = FiFind(work->icao, work->callsign);
        if (f)
        {
            strcpy(f->airline, work->airline);
            strcpy(f->flight, work->flight);
            strcpy(f->type, work->type);
            strcpy(f->reg, work->reg);
            strcpy(f->from, work->from);
            strcpy(f->to, work->to);
            strcpy(f->shortType, work->shortType);
            strcpy(f->photo, work->photo);
            f->prio = false;
            f->state = FI_DONE;
            f->lastTryMs = NowMs();
        }
        xSemaphoreGive(fiMutex);

        /* refresh the display (info panel + radar labels) */
        if (lvgl_port_lock(-1))
        {
            Extras_FillLabels();
            UpdateSelectedAircraftUI();
            Radar_Refresh();
            lvgl_port_unlock();
        }

        /* keep going while there is more to fetch */
        xTaskNotifyGive(fiTask);

        /* be polite to the free service */
        vTaskDelay(pdMS_TO_TICKS(300));
    }
}

/* ------------------------------------------------------------------ */
/* UI: right panel with new fields                                      */
/* ------------------------------------------------------------------ */

static lv_obj_t *lblAirline, *lblFlight, *lblType, *lblReg;
static lv_obj_t *lblAlt, *lblSpeed, *lblFrom, *lblTo;
static lv_obj_t *lblRegTitle;
static void PhotoOpenCb(lv_event_t *e);

static lv_obj_t *MakeCard(lv_obj_t *parent,
                          const char *title,
                          uint32_t valueColor)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_set_height(card, 50);
    lv_obj_set_width(card, lv_pct(100));
    lv_obj_clear_flag(card, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    ui_object_set_themeable_style_property(card, LV_PART_MAIN | LV_STATE_DEFAULT,
                                           LV_STYLE_BG_COLOR, _ui_theme_color_CardBG);
    ui_object_set_themeable_style_property(card, LV_PART_MAIN | LV_STATE_DEFAULT,
                                           LV_STYLE_BG_OPA, _ui_theme_alpha_CardBG);

    lv_obj_t *t = lv_label_create(card);
    lv_obj_set_pos(t, 10, 2);
    lv_label_set_text(t, title);
    ui_object_set_themeable_style_property(t, LV_PART_MAIN | LV_STATE_DEFAULT,
                                           LV_STYLE_TEXT_COLOR, _ui_theme_color_Gray);
    ui_object_set_themeable_style_property(t, LV_PART_MAIN | LV_STATE_DEFAULT,
                                           LV_STYLE_TEXT_OPA, _ui_theme_alpha_Gray);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_12, 0);

    lv_obj_t *v = lv_label_create(card);
    lv_obj_set_width(v, lv_pct(92));
    lv_obj_align(v, LV_ALIGN_BOTTOM_MID, 0, -5);
    lv_label_set_long_mode(v, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(v, lv_color_hex(valueColor), 0);
    lv_obj_set_style_text_font(v, &lv_font_montserrat_16, 0);
    lv_label_set_text(v, "-");
    return v;
}

static void BuildRightPanel(void)
{
    /* hide the original cards (Name, Altitude, Speed, Origin, Category, Heading) */
    lv_obj_add_flag(ui_ContainerCard4, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_ContainerCard5, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_ContainerCard6, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_ContainerCard7, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_ContainerCard9, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_ContainerCard10, LV_OBJ_FLAG_HIDDEN);

    lv_label_set_text(ui_Label1, TR("Aktives Flugzeug", "Active aircraft"));
    lv_obj_set_style_text_color(ui_Label1, lv_palette_main(LV_PALETTE_YELLOW), 0);

    lblAirline = MakeCard(ui_PanelRight, "Airline", 0xF98A00);
    lblFlight = MakeCard(ui_PanelRight, TR("Flugnummer", "Flight number"), 0xF98A00);
    lblType = MakeCard(ui_PanelRight, TR("Flugzeugtyp", "Aircraft type"), 0xFFFFFF);
    lblReg = MakeCard(ui_PanelRight, TR("Kennzeichen", "Registration"), 0xFFFFFF);
    {
        lv_obj_t *card = lv_obj_get_parent(lblReg);
        lblRegTitle = lv_obj_get_child(card, 0);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(card, lv_color_hex(0x2A3050), LV_STATE_PRESSED);
        lv_obj_add_event_cb(card, PhotoOpenCb, LV_EVENT_CLICKED, NULL);
    }
    lblAlt = MakeCard(ui_PanelRight, TR("Hoehe", "Altitude"), 0x00A4F9);
    lblSpeed = MakeCard(ui_PanelRight, TR("Geschwindigkeit", "Speed"), 0x00A4F9);
    lblFrom = MakeCard(ui_PanelRight, TR("Start", "From"), 0xFF4A4A);
    lblTo = MakeCard(ui_PanelRight, TR("Ziel", "To"), 0x00F912);

    /* keep the old pointers valid for any remaining code */
    uic_LabelCraftAlt = lblAlt;
    uic_LabelCraftSpeed = lblSpeed;
}

/* 34850 -> "34.850" */
static void Thousands(long v, char *out, size_t size)
{
    char tmp[16];
    bool neg = v < 0;
    if (neg)
        v = -v;
    snprintf(tmp, sizeof(tmp), "%ld", v);
    int len = strlen(tmp), o = 0;
    if (neg && o + 1 < (int)size)
        out[o++] = '-';
    for (int i = 0; i < len && o + 2 < (int)size; i++)
    {
        if (i > 0 && (len - i) % 3 == 0)
            out[o++] = '.';
        out[o++] = tmp[i];
    }
    out[o] = 0;
}

static void SetIfChanged(lv_obj_t *l, const char *txt)
{
    const char *cur = lv_label_get_text(l);
    if (!cur || strcmp(cur, txt) != 0)
        lv_label_set_text(l, txt);
}

/* ------------------------------------------------------------------ */
/* Aircraft photo popup                                                 */
/* ------------------------------------------------------------------ */

#define PHOTO_MAX_BYTES (2 * 1024 * 1024)
#define PHOTO_MAX_W 740
#define PHOTO_MAX_H 380

static char curPhoto[160];
static char curReg[24];
static char curType[64];

static lv_obj_t *photoPopup;
static lv_obj_t *photoImg;
static lv_obj_t *photoSpinner;
static lv_obj_t *photoMsg;
static lv_img_dsc_t photoDsc;
static uint8_t *photoPixels;
static volatile int photoGen = 0;   /* changes each time the popup opens/closes */
static volatile bool photoBusy = false;

static void SetCurrentPhoto(const char *url, const char *reg, const char *type)
{
    snprintf(curPhoto, sizeof(curPhoto), "%s", url ? url : "");
    snprintf(curReg, sizeof(curReg), "%s", reg ? reg : "");
    snprintf(curType, sizeof(curType), "%s", type ? type : "");

    /* small picture symbol in the card title when a photo exists */
    if (lblRegTitle)
    {
        const char *t = curPhoto[0] ? TR("Kennzeichen  " LV_SYMBOL_IMAGE, "Registration  " LV_SYMBOL_IMAGE)
                                    : TR("Kennzeichen", "Registration");
        if (strcmp(lv_label_get_text(lblRegTitle), t) != 0)
            lv_label_set_text(lblRegTitle, t);
    }
}

typedef struct
{
    const uint8_t *data;
    size_t len;
    size_t pos;
    uint8_t *out;
    int outW;
} JpgCtx;

static size_t JpgIn(JDEC *jd, uint8_t *buf, size_t n)
{
    JpgCtx *c = (JpgCtx *)jd->device;
    if (c->pos + n > c->len)
        n = c->len - c->pos;
    if (buf)
        memcpy(buf, c->data + c->pos, n);
    c->pos += n;
    return n;
}

static int JpgOut(JDEC *jd, void *bitmap, JRECT *r)
{
    JpgCtx *c = (JpgCtx *)jd->device;
    const uint8_t *src = (const uint8_t *)bitmap; /* RGB888 */
    for (int y = r->top; y <= r->bottom; y++)
    {
        lv_color_t *dst = (lv_color_t *)c->out + y * c->outW + r->left;
        for (int x = r->left; x <= r->right; x++)
        {
            *dst++ = lv_color_make(src[0], src[1], src[2]);
            src += 3;
        }
    }
    return 1;
}

static void PhotoClose(void)
{
    photoGen++;
    if (photoPopup)
    {
        lv_obj_del(photoPopup);
        photoPopup = NULL;
        photoImg = NULL;
        photoSpinner = NULL;
        photoMsg = NULL;
    }
    if (photoPixels)
    {
        free(photoPixels);
        photoPixels = NULL;
    }
}

static void PhotoCloseCb(lv_event_t *e)
{
    PhotoClose();
}

static void PhotoMessage(const char *txt)
{
    if (photoSpinner)
        lv_obj_add_flag(photoSpinner, LV_OBJ_FLAG_HIDDEN);
    if (photoMsg)
    {
        lv_label_set_text(photoMsg, txt);
        lv_obj_clear_flag(photoMsg, LV_OBJ_FLAG_HIDDEN);
    }
}

typedef struct
{
    char url[160];
    int gen;
} PhotoJob;

static void PhotoTask(void *arg)
{
    PhotoJob *job = (PhotoJob *)arg;
    const char *err = NULL;
    uint8_t *jpg = heap_caps_malloc(PHOTO_MAX_BYTES, MALLOC_CAP_SPIRAM);
    void *pool = heap_caps_malloc(16 * 1024, MALLOC_CAP_SPIRAM);
    uint8_t *pixels = NULL;
    int w = 0, h = 0;

    if (!jpg || !pool)
    {
        err = TR("Zu wenig Speicher.", "Not enough memory.");
        goto done;
    }

    int got = 0;
    int st = HttpRequestEx(job->url, NULL, (char *)jpg, PHOTO_MAX_BYTES, &got);
    ESP_LOGI(TAG, "photo %s -> %d (%d bytes)", job->url, st, got);
    if (st == -2)
    {
        err = TR("Das Foto ist zu gross fuer den Bildschirm.", "The photo is too large for this screen.");
        goto done;
    }
    if (st != 200 || got < 100)
    {
        err = TR("Foto konnte nicht geladen werden.", "The photo could not be loaded.");
        goto done;
    }
    size_t len = (size_t)got;

    JpgCtx ctx = {.data = jpg, .len = len, .pos = 0};
    JDEC jd;
    JRESULT r = jd_prepare(&jd, JpgIn, pool, 16 * 1024, &ctx);
    if (r != JDR_OK)
    {
        ESP_LOGW(TAG, "jd_prepare %d", r);
        err = (r == JDR_FMT3) ? TR("Dieses Bildformat kann der Bildschirm nicht anzeigen.",
                                   "This image format cannot be shown on this screen.")
                              : TR("Foto ist beschaedigt.", "The photo is damaged.");
        goto done;
    }

    /* scale down (1/1, 1/2, 1/4, 1/8) until it fits */
    uint8_t scale = 0;
    while (scale < 3 &&
           ((jd.width >> scale) > PHOTO_MAX_W || (jd.height >> scale) > PHOTO_MAX_H))
        scale++;

    w = jd.width >> scale;
    h = jd.height >> scale;
    pixels = heap_caps_malloc((size_t)w * h * sizeof(lv_color_t), MALLOC_CAP_SPIRAM);
    if (!pixels)
    {
        err = "Zu wenig Speicher.";
        goto done;
    }
    ctx.out = pixels;
    ctx.outW = w;

    r = jd_decomp(&jd, JpgOut, scale);
    if (r != JDR_OK)
    {
        err = TR("Foto konnte nicht entpackt werden.", "The photo could not be decoded.");
        goto done;
    }

done:
    free(jpg);
    free(pool);

    if (lvgl_port_lock(-1))
    {
        if (job->gen == photoGen && photoPopup)
        {
            if (err)
            {
                PhotoMessage(err);
                free(pixels);
            }
            else
            {
                photoPixels = pixels;
                memset(&photoDsc, 0, sizeof(photoDsc));
                photoDsc.header.always_zero = 0;
                photoDsc.header.cf = LV_IMG_CF_TRUE_COLOR;
                photoDsc.header.w = w;
                photoDsc.header.h = h;
                photoDsc.data_size = (uint32_t)w * h * sizeof(lv_color_t);
                photoDsc.data = pixels;
                lv_img_set_src(photoImg, &photoDsc);

                /* enlarge small pictures to use the space */
                int zx = PHOTO_MAX_W * 256 / w;
                int zy = PHOTO_MAX_H * 256 / h;
                int z = zx < zy ? zx : zy;
                if (z > 512)
                    z = 512;
                if (z < 256)
                    z = 256;
                lv_img_set_zoom(photoImg, z);
                lv_img_set_antialias(photoImg, false);
                lv_obj_center(photoImg);

                if (photoSpinner)
                    lv_obj_add_flag(photoSpinner, LV_OBJ_FLAG_HIDDEN);
            }
        }
        else
        {
            free(pixels); /* popup was closed meanwhile */
        }
        lvgl_port_unlock();
    }
    else
    {
        free(pixels);
    }

    free(job);
    photoBusy = false;
    vTaskDelete(NULL);
}

static void PhotoOpenCb(lv_event_t *e)
{
    if (photoPopup)
        return;

    photoGen++;

    photoPopup = lv_obj_create(lv_layer_top());
    lv_obj_set_size(photoPopup, 800, 480);
    lv_obj_center(photoPopup);
    lv_obj_clear_flag(photoPopup, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(photoPopup, lv_color_hex(0x05080F), 0);
    lv_obj_set_style_bg_opa(photoPopup, 250, 0);
    lv_obj_set_style_radius(photoPopup, 0, 0);
    lv_obj_set_style_border_width(photoPopup, 0, 0);
    lv_obj_set_style_pad_all(photoPopup, 0, 0);
    lv_obj_add_flag(photoPopup, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(photoPopup, PhotoCloseCb, LV_EVENT_CLICKED, NULL); /* tap anywhere */

    lv_obj_t *title = lv_label_create(photoPopup);
    char t[128];
    snprintf(t, sizeof(t), "%s%s%s", curReg, curType[0] ? "   " : "", curType);
    lv_label_set_text(title, t);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(title, lv_palette_main(LV_PALETTE_YELLOW), 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 20, 18);

    lv_obj_t *btn = lv_btn_create(photoPopup);
    lv_obj_set_size(btn, 150, 46);
    lv_obj_align(btn, LV_ALIGN_TOP_RIGHT, -14, 8);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x3A3F55), 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_t *bl = lv_label_create(btn);
    lv_label_set_text(bl, TR(LV_SYMBOL_CLOSE "  Schliessen", LV_SYMBOL_CLOSE "  Close"));
    lv_obj_center(bl);
    lv_obj_add_event_cb(btn, PhotoCloseCb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *area = lv_obj_create(photoPopup);
    lv_obj_remove_style_all(area);
    lv_obj_set_size(area, PHOTO_MAX_W, PHOTO_MAX_H);
    lv_obj_align(area, LV_ALIGN_TOP_MID, 0, 64);
    lv_obj_clear_flag(area, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    photoImg = lv_img_create(area);
    lv_obj_center(photoImg);

    photoSpinner = lv_spinner_create(area, 1000, 60);
    lv_obj_set_size(photoSpinner, 60, 60);
    lv_obj_center(photoSpinner);

    photoMsg = lv_label_create(area);
    lv_obj_set_width(photoMsg, 600);
    lv_label_set_long_mode(photoMsg, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(photoMsg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(photoMsg, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(photoMsg, lv_color_hex(0x9AA0B5), 0);
    lv_obj_center(photoMsg);
    lv_obj_add_flag(photoMsg, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *credit = lv_label_create(photoPopup);
    lv_label_set_text(credit, TR("Foto: airport-data.com   -   antippen zum Schliessen", "Photo: airport-data.com   -   tap to close"));
    lv_obj_set_style_text_font(credit, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(credit, lv_color_hex(0x6B7290), 0);
    lv_obj_align(credit, LV_ALIGN_BOTTOM_MID, 0, -10);

    if (!curPhoto[0])
    {
        PhotoMessage(curReg[0] ? TR("Fuer dieses Flugzeug gibt es kein Foto.", "There is no photo of this aircraft.")
                               : TR("Noch keine Daten zu diesem Flugzeug.", "No data for this aircraft yet."));
        return;
    }

    if (photoBusy)
    {
        PhotoMessage(TR("Einen Moment bitte, das letzte Foto laedt noch.", "Please wait, the last photo is still loading."));
        return;
    }

    PhotoJob *job = malloc(sizeof(PhotoJob));
    if (!job)
    {
        PhotoMessage("Zu wenig Speicher.");
        return;
    }
    snprintf(job->url, sizeof(job->url), "%s", curPhoto);
    job->gen = photoGen;
    photoBusy = true;
    if (xTaskCreatePinnedToCore(PhotoTask, "Photo", 16384, job, 3, NULL, 0) != pdPASS)
    {
        free(job);
        photoBusy = false;
        PhotoMessage("Zu wenig Speicher.");
    }
}

void Extras_ClearAircraft(void)
{
    if (!lblAirline)
        return;
    SetCurrentPhoto("", "", "");
    SetIfChanged(lblAirline, "-");
    SetIfChanged(lblFlight, "-");
    SetIfChanged(lblType, "-");
    SetIfChanged(lblReg, "-");
    SetIfChanged(lblAlt, "-");
    SetIfChanged(lblSpeed, "-");
    SetIfChanged(lblFrom, "-");
    SetIfChanged(lblTo, "-");
}

void Extras_ShowAircraft(const char *icao24,
                         const char *callsignRaw,
                         float altitudeM,
                         float velocityMs)
{
    if (!lblAirline)
        return;

    char buf[48], n1[16], n2[16];
    Thousands((long)(altitudeM * 3.28084f + 0.5f), n1, sizeof(n1));
    Thousands((long)(altitudeM + 0.5f), n2, sizeof(n2));
    snprintf(buf, sizeof(buf), "%s ft / %s m", n1, n2);
    SetIfChanged(lblAlt, buf);
    snprintf(buf, sizeof(buf), "%.0f kn / %.0f km/h",
             velocityMs * 1.943844f, velocityMs * 3.6f);
    SetIfChanged(lblSpeed, buf);

    char icao[12];
    char cs[16];
    snprintf(icao, sizeof(icao), "%s", icao24 ? icao24 : "");
    snprintf(cs, sizeof(cs), "%s", callsignRaw ? callsignRaw : "");
    Trim(icao);
    Trim(cs);

    if (!fiCache || !icao[0])
    {
        SetIfChanged(lblFlight, cs[0] ? cs : "-");
        return;
    }

    FlightInfo copy;
    bool have = false;
    bool request = false;

    xSemaphoreTake(fiMutex, portMAX_DELAY);
    FlightInfo *f = FiFind(icao, cs);
    if (!f)
    {
        f = &fiCache[fiNext];
        fiNext = (fiNext + 1) % FI_CACHE_SIZE;
        memset(f, 0, sizeof(*f));
        strcpy(f->icao, icao);
        strcpy(f->callsign, cs);
        f->state = FI_PENDING;
        f->prio = true;
        request = true;
    }
    else if (f->state == FI_PENDING && !f->prio)
    {
        f->prio = true;
        request = true;
    }
    else if (f->state == FI_DONE &&
             !f->type[0] && !f->from[0] &&
             NowMs() - f->lastTryMs > 10 * 60 * 1000)
    {
        /* nothing found last time: try again after 10 minutes */
        f->state = FI_PENDING;
        f->prio = true;
        request = true;
    }
    copy = *f;
    have = (f->state == FI_DONE);
    xSemaphoreGive(fiMutex);

    if (request && fiTask)
        xTaskNotifyGive(fiTask);

    if (!have)
    {
        SetCurrentPhoto("", "", "");
        SetIfChanged(lblAirline, "...");
        SetIfChanged(lblFlight, cs[0] ? cs : "-");
        SetIfChanged(lblType, "...");
        SetIfChanged(lblReg, "...");
        SetIfChanged(lblFrom, "...");
        SetIfChanged(lblTo, "...");
        return;
    }

    SetCurrentPhoto(copy.photo, copy.reg, copy.type);

    SetIfChanged(lblAirline, copy.airline[0] ? copy.airline : "-");
    SetIfChanged(lblFlight, copy.flight[0] ? copy.flight : (cs[0] ? cs : "-"));
    SetIfChanged(lblType, copy.type[0] ? copy.type : "-");
    SetIfChanged(lblReg, copy.reg[0] ? copy.reg : "-");
    SetIfChanged(lblFrom, copy.from[0] ? copy.from : "-");
    SetIfChanged(lblTo, copy.to[0] ? copy.to : "-");
}

/* ------------------------------------------------------------------ */
/* Radar labels: flight number or aircraft type for every aircraft      */
/* ------------------------------------------------------------------ */

/* ICAO type code -> the well-known main type (variants are shown in the panel) */
static const char *const typeMap[][2] = {
    /* Airbus */
    {"A19N", "A319"}, {"A20N", "A320"}, {"A21N", "A321"},
    {"A306", "A300"}, {"A30B", "A300"}, {"A310", "A310"},
    {"A332", "A330"}, {"A333", "A330"}, {"A337", "A330"}, {"A338", "A330"}, {"A339", "A330"},
    {"A342", "A340"}, {"A343", "A340"}, {"A345", "A340"}, {"A346", "A340"},
    {"A359", "A350"}, {"A35K", "A350"},
    {"A388", "A380"},
    {"BCS1", "A220"}, {"BCS3", "A220"},
    /* Boeing */
    {"B731", "B737"}, {"B732", "B737"}, {"B733", "B737"}, {"B734", "B737"}, {"B735", "B737"},
    {"B736", "B737"}, {"B737", "B737"}, {"B738", "B737"}, {"B739", "B737"},
    {"B37M", "B737"}, {"B38M", "B737"}, {"B39M", "B737"}, {"B3XM", "B737"},
    {"B741", "B747"}, {"B742", "B747"}, {"B743", "B747"}, {"B744", "B747"}, {"B748", "B747"},
    {"B752", "B757"}, {"B753", "B757"},
    {"B762", "B767"}, {"B763", "B767"}, {"B764", "B767"},
    {"B772", "B777"}, {"B773", "B777"}, {"B77L", "B777"}, {"B77W", "B777"},
    {"B778", "B777"}, {"B779", "B777"},
    {"B788", "B787"}, {"B789", "B787"}, {"B78X", "B787"},
    /* Embraer */
    {"E170", "E170"}, {"E75L", "E175"}, {"E75S", "E175"},
    {"E190", "E190"}, {"E290", "E190"}, {"E195", "E195"}, {"E295", "E195"},
    /* Bombardier / others */
    {"CRJ2", "CRJ200"}, {"CRJ7", "CRJ700"}, {"CRJ9", "CRJ900"}, {"CRJX", "CRJ1000"},
    {"DH8A", "Dash 8"}, {"DH8B", "Dash 8"}, {"DH8C", "Dash 8"}, {"DH8D", "Q400"},
    {"AT43", "ATR42"}, {"AT45", "ATR42"}, {"AT46", "ATR42"},
    {"AT72", "ATR72"}, {"AT75", "ATR72"}, {"AT76", "ATR72"},
    {"SF34", "Saab 340"}, {"SB20", "Saab 2000"},
    {"F100", "Fokker 100"}, {"F70", "Fokker 70"},
    {"MD11", "MD-11"}, {"MD82", "MD-80"}, {"MD83", "MD-80"}, {"MD88", "MD-80"},
    {"C25A", "Citation"}, {"C25B", "Citation"}, {"C25C", "Citation"}, {"C56X", "Citation"},
    {"C680", "Citation"}, {"C68A", "Citation"}, {"C700", "Citation"},
    {"GLF4", "Gulfstream"}, {"GLF5", "Gulfstream"}, {"GLF6", "Gulfstream"}, {"GL7T", "Gulfstream"},
    {"GLEX", "Global"}, {"GL5T", "Global"},
    {"PC12", "PC-12"}, {"PC24", "PC-24"},
};

static const char *MainType(const char *code)
{
    for (size_t i = 0; i < sizeof(typeMap) / sizeof(typeMap[0]); i++)
        if (strcmp(code, typeMap[i][0]) == 0)
            return typeMap[i][1];
    return code; /* unknown code: show as delivered */
}

void Extras_FillLabels(void)
{
    if (!fiCache)
        return;

    bool request = false;

    xSemaphoreTake(fiMutex, portMAX_DELAY);

    for (int n = 0; n < gAircraftCount; n++)
    {
        Aircraft *a = &gAircraft[n];
        char icao[12], cs[16];
        snprintf(icao, sizeof(icao), "%s", a->icao24);
        snprintf(cs, sizeof(cs), "%s", a->callsign);
        Trim(icao);
        Trim(cs);

        /* defaults until the database answered */
        if (cs[0])
            FormatFlightNo(cs, NULL, a->labelFlight, sizeof(a->labelFlight));
        else
            snprintf(a->labelFlight, sizeof(a->labelFlight), "%.11s", icao);
        snprintf(a->labelType, sizeof(a->labelType), "...");

        if (!icao[0])
            continue;

        FlightInfo *f = FiFind(icao, cs);

        if (!f)
        {
            /* only fetch aircraft that are actually visible */
            if (!Radar_IsVisible(n))
                continue;
            f = &fiCache[fiNext];
            if (f->state == FI_PENDING && f->prio)
                continue; /* never evict a request for the selected one */
            fiNext = (fiNext + 1) % FI_CACHE_SIZE;
            memset(f, 0, sizeof(*f));
            strcpy(f->icao, icao);
            strcpy(f->callsign, cs);
            f->state = FI_PENDING;
            request = true;
            continue;
        }

        if (f->state != FI_DONE)
            continue;

        if (f->flight[0])
            snprintf(a->labelFlight, sizeof(a->labelFlight), "%.15s", f->flight);

        if (f->shortType[0])
            snprintf(a->labelType, sizeof(a->labelType), "%.11s", MainType(f->shortType));
        else if (f->type[0])
            snprintf(a->labelType, sizeof(a->labelType), "%.11s", f->type);
        else
            snprintf(a->labelType, sizeof(a->labelType), "?");
    }

    xSemaphoreGive(fiMutex);

    if (request && fiTask)
        xTaskNotifyGive(fiTask);
}

#define LABEL_NAMESPACE "radar"

static lv_obj_t *swLabel;
static void StyleSegmented(lv_obj_t *bm);

static void SaveU8(const char *key, uint8_t v)
{
    nvs_handle_t h;
    if (nvs_open(LABEL_NAMESPACE, NVS_READWRITE, &h) == ESP_OK)
    {
        nvs_set_u8(h, key, v);
        nvs_commit(h);
        nvs_close(h);
    }
}

static int LoadU8(const char *key, int def)
{
    nvs_handle_t h;
    uint8_t v = (uint8_t)def;
    if (nvs_open(LABEL_NAMESPACE, NVS_READONLY, &h) == ESP_OK)
    {
        nvs_get_u8(h, key, &v);
        nvs_close(h);
    }
    return v;
}

static void LabelSegCb(lv_event_t *e)
{
    uint16_t id = lv_btnmatrix_get_selected_btn(lv_event_get_target(e));
    if (id > 2)
        return;
    radarLabelMode = id; /* 0 = flight, 1 = type, 2 = off */
    SaveU8("lblmode", (uint8_t)id);
    Radar_Refresh();
}

static void SweepSegCb(lv_event_t *e)
{
    uint16_t id = lv_btnmatrix_get_selected_btn(lv_event_get_target(e));
    if (id > 1)
        return;
    radarSweepEnabled = (id == 0);
    SaveU8("sweep", radarSweepEnabled ? 1 : 0);
    Radar_Refresh();
}

/* small titled segmented control for the left column */
static lv_obj_t *LeftSegmented(lv_obj_t *parent, const char *title,
                               const char **map, int selected, lv_event_cb_t cb)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, lv_pct(100), 48);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = lv_label_create(card);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_12, 0);
    ui_object_set_themeable_style_property(t, LV_PART_MAIN | LV_STATE_DEFAULT,
                                           LV_STYLE_TEXT_COLOR, _ui_theme_color_Gray);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 0);

    lv_obj_t *bm = lv_btnmatrix_create(card);
    lv_btnmatrix_set_map(bm, map);
    lv_btnmatrix_set_btn_ctrl_all(bm, LV_BTNMATRIX_CTRL_CHECKABLE);
    lv_btnmatrix_set_one_checked(bm, true);
    StyleSegmented(bm);
    lv_obj_set_style_text_font(bm, &lv_font_montserrat_12, LV_PART_ITEMS);
    lv_obj_set_style_pad_all(bm, 2, LV_PART_MAIN);
    lv_obj_set_style_pad_gap(bm, 2, LV_PART_MAIN);
    lv_obj_set_size(bm, 104, 30);
    lv_obj_align(bm, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_btnmatrix_set_btn_ctrl(bm, selected, LV_BTNMATRIX_CTRL_CHECKED);
    lv_obj_add_event_cb(bm, cb, LV_EVENT_VALUE_CHANGED, NULL);
    return bm;
}

static void BuildLabelToggle(lv_obj_t *parent)
{
    static const char *lblDe[] = {"Flug", "Typ", "Aus", ""};
    static const char *lblEn[] = {"Flight", "Type", "Off", ""};
    static const char *swDe[] = {"An", "Aus", ""};
    static const char *swEn[] = {"On", "Off", ""};

    radarLabelMode = LoadU8("lblmode", 0);
    if (radarLabelMode > 2)
        radarLabelMode = 0;
    radarSweepEnabled = LoadU8("sweep", 1) != 0;

    swLabel = LeftSegmented(parent, TR("Beschriftung", "Labels"),
                            Extras_IsGerman() ? lblDe : lblEn, radarLabelMode, LabelSegCb);
    /* "Flight" is the longest word: give the first part more room */
    lv_obj_set_width(swLabel, 106);
    lv_btnmatrix_set_btn_width(swLabel, 0, 4);
    lv_btnmatrix_set_btn_width(swLabel, 1, 3);
    lv_btnmatrix_set_btn_width(swLabel, 2, 3);
    LeftSegmented(parent, TR("Animation", "Animation"),
                  Extras_IsGerman() ? swDe : swEn, radarSweepEnabled ? 0 : 1, SweepSegCb);
}

/* ------------------------------------------------------------------ */
/* UI: settings screen                                                  */
/* ------------------------------------------------------------------ */

static const float rangeOptions[] = {10, 25, 50, 75, 100, 150, 200, 250};
#define RANGE_COUNT (sizeof(rangeOptions) / sizeof(rangeOptions[0]))

static lv_obj_t *ddRange;
static lv_obj_t *lblRangeLeft;
static lv_obj_t *lblWifiIcon;
static lv_obj_t *lblNetInfo;
static lv_obj_t *lblPos;
static lv_obj_t *lblGeoStatus;
static lv_obj_t *btnGeo;
static lv_obj_t *lblVersion;
static lv_obj_t *overlay;

static lv_obj_t *SettingsCard(lv_obj_t *parent, const char *title, int height)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_width(card, lv_pct(100));
    lv_obj_set_height(card, height);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(card, 6, 0);
    ui_object_set_themeable_style_property(card, LV_PART_MAIN | LV_STATE_DEFAULT,
                                           LV_STYLE_BG_COLOR, _ui_theme_color_CardBG);
    ui_object_set_themeable_style_property(card, LV_PART_MAIN | LV_STATE_DEFAULT,
                                           LV_STYLE_BG_OPA, _ui_theme_alpha_CardBG);
    lv_obj_set_style_pad_all(card, 10, 0);

    lv_obj_t *t = lv_label_create(card);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_16, 0);
    lv_obj_align(t, LV_ALIGN_TOP_LEFT, 0, 0);
    return card;
}

static lv_obj_t *SmallButton(lv_obj_t *parent, const char *txt, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_btn_create(parent);
    lv_obj_set_height(b, 44);
    lv_obj_set_width(b, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(b, 14, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    return b;
}

static void RangeChangedCb(lv_event_t *e)
{
    uint16_t sel = lv_dropdown_get_selected(ddRange);
    if (sel >= RANGE_COUNT)
        return;
    /* SetRadarSettings locks LVGL itself: we are in the LVGL task, so
       call the parts directly */
    float r = rangeOptions[sel];
    SaveRadarSettings(GetRadarLat(), GetRadarLon(), r);
    SetRadarRangeOnly(r);
    Extras_UpdateRangeUI(r);
    Radar_Refresh();
}

static void OpenCoordDialog(bool home);

static void ManualPosCb(lv_event_t *e)
{
    OpenCoordDialog(false);
}

static bool editingHome = false;
static lv_obj_t *lblHome;

static void UpdateHomeLabel(void)
{
    if (!lblHome)
        return;
    char buf[64];
    snprintf(buf, sizeof(buf), "Home:  %.4f , %.4f", (double)homeLat, (double)homeLon);
    lv_label_set_text(lblHome, buf);
}

static void HomeCb(lv_event_t *e)
{
    SetRadarSettings(homeLat, homeLon, GetRadarRange());
    if (lblGeoStatus)
        lv_label_set_text(lblGeoStatus, TR("Radar steht auf dem Home-Standort.", "Radar is centred on home."));
    Radar_Refresh();
}

static void OpenCoordDialog(bool home)
{
    editingHome = home;
    char buf[24];
    snprintf(buf, sizeof(buf), "%.4f", (double)(home ? homeLat : GetRadarLat()));
    lv_textarea_set_text(ui_TextLat, buf);
    snprintf(buf, sizeof(buf), "%.4f", (double)(home ? homeLon : GetRadarLon()));
    lv_textarea_set_text(ui_TextLon, buf);
    lv_label_set_text(ui_Label16,
                      home ? TR("Home-Standort festlegen\n(Breite / Laenge)",
                                "Set home position\n(latitude / longitude)")
                           : TR("Standort eingeben\n(Breite / Laenge)",
                                "Enter position\n(latitude / longitude)"));
    lv_keyboard_set_textarea(ui_KeyboardCoord, ui_TextLat);
    lv_obj_clear_flag(ui_DialogCoord, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(ui_DialogCoord);
}

static void EditHomeCb(lv_event_t *e)
{
    OpenCoordDialog(true);
}

/* called by the "Save" button of the coordinate dialog */
void Extras_CoordSave(float lat, float lon)
{
    if (editingHome)
    {
        SaveHome(lat, lon);
        UpdateHomeLabel();
        if (lblGeoStatus)
            lv_label_set_text(lblGeoStatus, TR("Home-Standort gespeichert.", "Home position saved."));
    }
    else
    {
        SetRadarSettings(lat, lon, GetRadarRange());
        if (lblGeoStatus)
            lv_label_set_text(lblGeoStatus, "");
    }
    editingHome = false;
}

static void GeoCb(lv_event_t *e)
{
    Extras_LocateViaWifi();
}

static void BackCb(lv_event_t *e)
{
    lv_obj_add_flag(ui_DialogCoord, LV_OBJ_FLAG_HIDDEN);
    lv_scr_load_anim(ui_Screen1, LV_SCR_LOAD_ANIM_FADE_ON, 300, 0, false);
}

static void StyleSegmented(lv_obj_t *bm)
{
    lv_obj_set_style_bg_color(bm, lv_color_hex(0x1E2233), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bm, 255, LV_PART_MAIN);
    lv_obj_set_style_border_color(bm, lv_color_hex(0x6B7290), LV_PART_MAIN);
    lv_obj_set_style_border_width(bm, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(bm, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_all(bm, 3, LV_PART_MAIN);
    lv_obj_set_style_pad_gap(bm, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bm, lv_color_hex(0x1E2233), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(bm, 255, LV_PART_ITEMS);
    lv_obj_set_style_text_color(bm, lv_color_hex(0x8A90A8), LV_PART_ITEMS);
    lv_obj_set_style_shadow_width(bm, 0, LV_PART_ITEMS);
    lv_obj_set_style_radius(bm, 6, LV_PART_ITEMS);
    lv_obj_set_style_text_font(bm, &lv_font_montserrat_14, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(bm, lv_color_hex(0x5A6078), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(bm, lv_color_white(), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(bm, lv_color_hex(0x7A8098), LV_PART_ITEMS | LV_STATE_PRESSED);
}

static void RestartTimerCb(lv_timer_t *t)
{
    esp_restart();
}

static void LangCb(lv_event_t *e)
{
    lv_obj_t *bm = lv_event_get_target(e);
    uint16_t id = lv_btnmatrix_get_selected_btn(bm);
    if (id > 1 || id == gLang)
        return;
    SaveLanguage(id);
    Extras_ShowOverlay(id ? "Sprache: Deutsch\nNeustart ..." : "Language: English\nRestarting ...");
    lv_timer_t *t = lv_timer_create(RestartTimerCb, 800, NULL);
    lv_timer_set_repeat_count(t, 1);
}

static void BuildSettingsScreen(void)
{
    /* hide the old layout of screen 3, we reuse its two buttons */
    lv_obj_add_flag(ui_Button4, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *scr = ui_Screen3;
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x0A1024), 0);
    lv_obj_set_style_bg_opa(scr, 255, 0);

    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, TR("Einstellungen", "Settings"));
    lv_obj_set_style_text_font(title, &lv_font_montserrat_26, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0x08FF00), 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 20, 15);

    lv_obj_t *back = lv_btn_create(scr);
    lv_obj_set_size(back, 120, 50);
    lv_obj_align(back, LV_ALIGN_TOP_RIGHT, -20, 10);
    lv_obj_t *bl = lv_label_create(back);
    lv_label_set_text(bl, TR(LV_SYMBOL_LEFT " Fertig", LV_SYMBOL_LEFT " Done"));
    lv_obj_center(bl);
    lv_obj_add_event_cb(back, BackCb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *col = lv_obj_create(scr);
    lv_obj_remove_style_all(col);
    lv_obj_set_size(col, 760, 402);
    lv_obj_align(col, LV_ALIGN_BOTTOM_MID, 0, -6);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, 10, 0);
    lv_obj_add_flag(col, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(col, LV_DIR_VER);

    /* --- radius --- */
    lv_obj_t *c1 = SettingsCard(col, TR("Radar-Radius", "Radar range"), 58);
    ddRange = lv_dropdown_create(c1);
    lv_dropdown_set_options(ddRange,
                            "10 km\n25 km\n50 km\n75 km\n100 km\n150 km\n200 km\n250 km");
    lv_obj_set_width(ddRange, 160);
    lv_obj_align(ddRange, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(ddRange, RangeChangedCb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_t *hint = lv_label_create(c1);
    lv_label_set_text(hint, TR("Wie weit das Radar schaut", "How far the radar looks"));
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x9AA0B5), 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    /* --- position --- */
    lv_obj_t *c2 = SettingsCard(col, TR("Standort (Mitte des Radars)", "Position (centre of the radar)"), 124);
    lblPos = lv_label_create(c2);
    lv_obj_set_style_text_font(lblPos, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lblPos, lv_color_hex(0x00A4F9), 0);
    lv_obj_align(lblPos, LV_ALIGN_TOP_LEFT, 0, 28);
    lv_label_set_text(lblPos, "-");

    lblHome = lv_label_create(c2);
    lv_obj_set_style_text_font(lblHome, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lblHome, lv_color_hex(0xC5CBE0), 0);
    lv_obj_align(lblHome, LV_ALIGN_TOP_LEFT, 0, 62);
    UpdateHomeLabel();

    lblGeoStatus = lv_label_create(c2);
    lv_obj_set_width(lblGeoStatus, 380);
    lv_label_set_long_mode(lblGeoStatus, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(lblGeoStatus, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(lblGeoStatus, lv_color_hex(0x9AA0B5), 0);
    lv_obj_align(lblGeoStatus, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_label_set_text(lblGeoStatus, "");

    lv_obj_t *row = lv_obj_create(c2);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_SIZE_CONTENT, 44);
    lv_obj_align(row, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row, 12, 0);
    SmallButton(row, LV_SYMBOL_HOME " Home", HomeCb);
    SmallButton(row, TR(LV_SYMBOL_EDIT " Manuell", LV_SYMBOL_EDIT " Edit"), ManualPosCb);
    btnGeo = SmallButton(row, TR(LV_SYMBOL_WIFI " WLAN", LV_SYMBOL_WIFI " WiFi"), GeoCb);

    lv_obj_t *hb = SmallButton(c2, TR(LV_SYMBOL_HOME " Home festlegen", LV_SYMBOL_HOME " Set home"), EditHomeCb);
    lv_obj_align(hb, LV_ALIGN_TOP_RIGHT, 0, 54);
    lv_obj_set_style_bg_color(hb, lv_color_hex(0x3A3F55), 0);

    /* --- wifi / api: reuse existing buttons --- */
    lv_obj_t *c3 = SettingsCard(col, TR("WLAN & OpenSky-Zugang", "WiFi & OpenSky access"), 136);
    lblNetInfo = lv_label_create(c3);
    lv_obj_set_width(lblNetInfo, 720);
    lv_label_set_long_mode(lblNetInfo, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(lblNetInfo, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lblNetInfo, lv_color_hex(0x9AA0B5), 0);
    lv_obj_align(lblNetInfo, LV_ALIGN_TOP_LEFT, 0, 24);
    lv_label_set_text(lblNetInfo, "-");
    lv_obj_t *row2 = lv_obj_create(c3);
    lv_obj_remove_style_all(row2);
    lv_obj_set_size(row2, LV_SIZE_CONTENT, 44);
    lv_obj_align(row2, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_flex_flow(row2, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row2, 12, 0);
    lv_obj_set_parent(ui_Button8, row2);
    lv_obj_set_parent(ui_Button9, row2);
    lv_obj_set_pos(ui_Button8, 0, 0);
    lv_obj_set_pos(ui_Button9, 0, 0);
    lv_obj_set_height(ui_Button8, 44);
    lv_obj_set_height(ui_Button9, 44);
    lv_obj_set_style_pad_hor(ui_Button8, 18, 0);
    lv_obj_set_style_pad_hor(ui_Button9, 18, 0);
    lv_label_set_text(ui_Label9, TR("WLAN vergessen", "Forget WiFi"));
    lv_label_set_text(ui_Label10, TR("API-Zugang vergessen", "Forget API access"));
    lv_obj_add_flag(ui_Container8, LV_OBJ_FLAG_HIDDEN);

    /* --- firmware --- */
    lv_obj_t *c4 = SettingsCard(col, TR("Firmware & Sprache", "Firmware & language"), 54);
    lblVersion = lv_label_create(c4);
    lv_obj_set_width(lblVersion, 720);
    lv_label_set_long_mode(lblVersion, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(lblVersion, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lblVersion, lv_color_hex(0x9AA0B5), 0);
    lv_obj_align(lblVersion, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    char vbuf[160];
    snprintf(vbuf, sizeof(vbuf), "Version %s", Extras_Version());
    lv_label_set_text(lblVersion, vbuf);
    lv_obj_align(lblVersion, LV_ALIGN_TOP_LEFT, 215, 2);

    static const char *langMap[] = {"English", "Deutsch", ""};
    lv_obj_t *lang = lv_btnmatrix_create(c4);
    lv_btnmatrix_set_map(lang, langMap);
    lv_btnmatrix_set_btn_ctrl_all(lang, LV_BTNMATRIX_CTRL_CHECKABLE);
    lv_btnmatrix_set_one_checked(lang, true);
    lv_btnmatrix_set_btn_ctrl(lang, gLang, LV_BTNMATRIX_CTRL_CHECKED);
    StyleSegmented(lang);
    lv_obj_set_size(lang, 220, 34);
    lv_obj_align(lang, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(lang, LangCb, LV_EVENT_VALUE_CHANGED, NULL);

    /* move the coordinate dialog (with keyboard) to this screen */
    lv_obj_set_parent(ui_DialogCoord, scr);
    lv_obj_align(ui_DialogCoord, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_height(ui_DialogCoord, lv_pct(100));
    lv_obj_set_style_text_align(ui_Label16, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(ui_Label27, TR("Speichern", "Save"));
    lv_label_set_text(ui_Label28, TR("Abbrechen", "Cancel"));
    lv_textarea_set_placeholder_text(ui_TextLat, TR("Breite z.B. 48.3538", "Latitude e.g. 48.3538"));
    lv_textarea_set_placeholder_text(ui_TextLon, TR("Laenge z.B. 11.7861", "Longitude e.g. 11.7861"));
    lv_obj_set_width(ui_TextLat, 170);
    lv_obj_set_width(ui_TextLon, 170);
}

void Extras_UpdateRangeUI(float rangeKm)
{
    if (lblRangeLeft)
    {
        char buf[24];
        snprintf(buf, sizeof(buf), "%d km", (int)(rangeKm + 0.5f));
        lv_label_set_text(lblRangeLeft, buf);
    }

    if (ddRange)
    {
        int best = 0;
        float bestDiff = 1e9f;
        for (int i = 0; i < (int)RANGE_COUNT; i++)
        {
            float d = rangeOptions[i] - rangeKm;
            if (d < 0)
                d = -d;
            if (d < bestDiff)
            {
                bestDiff = d;
                best = i;
            }
        }
        if (lv_dropdown_get_selected(ddRange) != best)
            lv_dropdown_set_selected(ddRange, best);
    }
}

void Extras_UpdatePositionUI(float lat, float lon)
{
    if (lblPos)
    {
        char buf[48];
        snprintf(buf, sizeof(buf), "%.4f , %.4f", (double)lat, (double)lon);
        lv_label_set_text(lblPos, buf);
    }
}

void Extras_ShowOverlay(const char *text)
{
    if (!text)
    {
        if (overlay)
        {
            lv_obj_del(overlay);
            overlay = NULL;
        }
        return;
    }

    if (!overlay)
    {
        overlay = lv_obj_create(lv_layer_top());
        lv_obj_set_size(overlay, lv_pct(100), lv_pct(100));
        lv_obj_set_style_bg_color(overlay, lv_color_hex(0x0A1024), 0);
        lv_obj_set_style_bg_opa(overlay, 235, 0);
        lv_obj_set_style_border_width(overlay, 0, 0);
        lv_obj_set_style_radius(overlay, 0, 0);
        lv_obj_t *l = lv_label_create(overlay);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_26, 0);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_center(l);
    }
    lv_label_set_text(lv_obj_get_child(overlay, 0), text);
}

static void StyleArrow(lv_obj_t *btn)
{
    lv_color_t y = lv_palette_main(LV_PALETTE_YELLOW);
    lv_obj_set_style_bg_color(btn, lv_color_black(), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(btn, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x3A3300), LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn, y, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(btn, 2, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_opa(btn, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(btn, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(btn, y, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_t *l = lv_obj_get_child(btn, 0);
    if (l)
        lv_obj_set_style_text_color(l, y, 0);
}

extern bool wifiConnectedState;

static void StatusTimerCb(lv_timer_t *t)
{
    const char *ip = lv_label_get_text(ui_LabelIPData);
    const char *ssid = lv_label_get_text(ui_LabelWifiName);
    bool hasIp = ip && strcmp(ip, "0.0.0.0") != 0 && ip[0];
    bool ok = wifiConnectedState && hasIp;

    if (lblWifiIcon)
        lv_obj_set_style_text_color(lblWifiIcon,
                                    ok ? lv_color_hex(0x00F912)
                                       : lv_palette_main(LV_PALETTE_RED),
                                    0);

    if (lblNetInfo)
    {
        char buf[200];
        if (ok)
            snprintf(buf, sizeof(buf),
                     TR("Verbunden mit: %s     IP-Adresse: %s\n"
                        "Fuer Updates und Zugangsdaten: http://%s im Browser oeffnen.",
                        "Connected to: %s     IP address: %s\n"
                        "For updates and credentials open http://%s in a browser."),
                     ssid ? ssid : "-", ip, ip);
        else
            snprintf(buf, sizeof(buf), "%s", TR("Nicht verbunden.", "Not connected."));
        if (strcmp(lv_label_get_text(lblNetInfo), buf) != 0)
            lv_label_set_text(lblNetInfo, buf);
    }

    /* hint while OpenSky access is missing: show the address directly */
    if (hasIp)
    {
        char buf[160];
        snprintf(buf, sizeof(buf),
                 TR("Im Browser http://%s oeffnen und die Datei "
                    "credentials.json hochladen.",
                    "Open http://%s in a browser and upload "
                    "the file credentials.json."), ip);
        if (strcmp(lv_label_get_text(ui_Label3), buf) != 0)
            lv_label_set_text(ui_Label3, buf);
    }
}

static void RadarTapCb(lv_event_t *e)
{
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev)
        return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    if (Radar_SelectAt(p.x, p.y))
    {
        Radar_Refresh();
        UpdateSelectedAircraftUI();
    }
}

static void BuildMainLayout(void)
{
    const int leftW = 110;
    const int rightW = 210;

    /* no footer: the radar gets the full height */
    lv_obj_add_flag(ui_PanelBottom, LV_OBJ_FLAG_HIDDEN);

    /* ---- left column ---- */
    lv_obj_set_size(ui_ContainerLeft, leftW, 480);
    lv_obj_align(ui_ContainerLeft, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_pad_all(ui_ContainerLeft, 0, 0);
    lv_obj_set_style_pad_top(ui_ContainerLeft, 8, 0);
    lv_obj_set_style_pad_bottom(ui_ContainerLeft, 8, 0);

    lv_label_set_text(ui_Label21, "Flight\nRadar");
    lv_obj_set_style_text_align(ui_Label21, LV_TEXT_ALIGN_CENTER, 0);
    ApplyOwnerLabel();

    lv_obj_set_width(ui_PanelLeft, lv_pct(100));
    lv_obj_set_x(ui_PanelLeft, 0);
    lv_label_set_text(ui_Label12, "STATUS");
    lv_label_set_text(ui_Label13, TR("Flugzeuge", "Aircraft"));
    lv_label_set_text(ui_Label14, TR("Aktualisiert", "Updated"));
    lv_label_set_text(ui_LabelAPIRefresh, "-");
    lv_obj_add_flag(ui_Image2, LV_OBJ_FLAG_HIDDEN);   /* no refresh icon */

    /* aircraft count: yellow, right-aligned next to the plane icon,
       both on the same height */
    lv_color_t yellow = lv_palette_main(LV_PALETTE_YELLOW);
    /* number + plane icon as one centred group */
    lv_obj_t *grp = lv_obj_create(ui_ContainerCard1);
    lv_obj_remove_style_all(grp);
    lv_obj_set_size(grp, LV_SIZE_CONTENT, 34);
    lv_obj_clear_flag(grp, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(grp, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(grp, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(grp, 6, 0);
    lv_obj_align(grp, LV_ALIGN_BOTTOM_MID, 0, -4);

    lv_obj_set_parent(ui_LabelPlaneCount, grp);
    lv_obj_set_parent(ui_Image1, grp);
    lv_obj_set_pos(ui_LabelPlaneCount, 0, 0);
    lv_obj_set_pos(ui_Image1, 0, 0);
    lv_obj_set_width(ui_LabelPlaneCount, LV_SIZE_CONTENT);
    lv_obj_set_style_text_color(ui_LabelPlaneCount, yellow, 0);
    lv_obj_set_style_img_recolor(ui_Image1, yellow, 0);
    lv_obj_set_style_img_recolor_opa(ui_Image1, 255, 0);

    /* other values centred as well */
    lv_obj_align(ui_LabelAPIRefresh, LV_ALIGN_BOTTOM_MID, 0, -10);

    lv_obj_t *rc = lv_obj_create(ui_PanelLeft);
    lv_obj_remove_style_all(rc);
    lv_obj_set_size(rc, lv_pct(100), 60);
    lv_obj_clear_flag(rc, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    ui_object_set_themeable_style_property(rc, LV_PART_MAIN | LV_STATE_DEFAULT,
                                           LV_STYLE_BG_COLOR, _ui_theme_color_CardBG);
    ui_object_set_themeable_style_property(rc, LV_PART_MAIN | LV_STATE_DEFAULT,
                                           LV_STYLE_BG_OPA, _ui_theme_alpha_CardBG);
    lv_obj_t *rt = lv_label_create(rc);
    lv_obj_set_pos(rt, 12, 4);
    lv_label_set_text(rt, "Radius");
    ui_object_set_themeable_style_property(rt, LV_PART_MAIN | LV_STATE_DEFAULT,
                                           LV_STYLE_TEXT_COLOR, _ui_theme_color_Gray);
    lv_obj_set_style_text_font(rt, &lv_font_montserrat_12, 0);
    lblRangeLeft = lv_label_create(rc);
    lv_obj_align(lblRangeLeft, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_set_style_text_font(lblRangeLeft, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lblRangeLeft, lv_color_white(), 0);
    lv_label_set_text(lblRangeLeft, "100 km");

    /* "show labels" is gone: labels are always shown */
    lv_obj_add_flag(ui_PanelLeft1, LV_OBJ_FLAG_HIDDEN);
    showAircraftLabels = true;

    /* spacer pushes the status row to the bottom */
    lv_obj_t *sp = lv_obj_create(ui_ContainerLeft);
    lv_obj_remove_style_all(sp);
    lv_obj_set_width(sp, 1);
    lv_obj_set_flex_grow(sp, 1);

    BuildLabelToggle(ui_ContainerLeft);

    lv_obj_t *row = lv_obj_create(ui_ContainerLeft);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, lv_pct(100), 50);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    /* gear button, small WiFi symbol to the right of it */
    lv_obj_set_parent(ui_Button1, row);
    lv_obj_set_size(ui_Button1, 50, 46);
    lv_obj_align(ui_Button1, LV_ALIGN_LEFT_MID, 10, 0);

    lblWifiIcon = lv_label_create(row);
    lv_label_set_text(lblWifiIcon, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_font(lblWifiIcon, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lblWifiIcon, lv_palette_main(LV_PALETTE_RED), 0);
    lv_obj_align(lblWifiIcon, LV_ALIGN_RIGHT_MID, -14, 0);
    lv_obj_set_style_bg_color(ui_Button1, lv_color_hex(0x3A3F55), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ui_Button1, lv_color_hex(0x555B75), LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(ui_Button1, 0, LV_PART_MAIN | LV_STATE_DEFAULT);

    /* ---- radar: as large as possible ---- */
    /* radar panel spans up to the right column -> equal gap left and right */
    lv_obj_set_size(ui_PanelRadar, 800 - leftW - rightW - 5, 480);
    lv_obj_align(ui_PanelRadar, LV_ALIGN_TOP_LEFT, leftW, 0);
    lv_obj_set_style_pad_all(ui_PanelRadar, 0, 0);
    lv_obj_set_style_border_width(ui_PanelRadar, 0, 0);
    lv_obj_set_style_radius(ui_PanelRadar, 0, 0);

    lv_obj_set_size(ui_Imageradar, 462, 462);
    lv_obj_align(ui_Imageradar, LV_ALIGN_CENTER, 1, 0);

    lv_obj_add_flag(ui_Label29, LV_OBJ_FLAG_HIDDEN);

    /* tap on an aircraft in the radar to make it the active one */
    lv_obj_add_flag(ui_Imageradar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(ui_Imageradar, RadarTapCb, LV_EVENT_CLICKED, NULL);

    lv_obj_align(ui_ButtonLeft, LV_ALIGN_BOTTOM_LEFT, 6, -6);
    lv_obj_align(ui_ButtonRight, LV_ALIGN_BOTTOM_RIGHT, -6, -6);
    StyleArrow(ui_ButtonLeft);
    StyleArrow(ui_ButtonRight);
    lv_obj_move_foreground(ui_ButtonLeft);
    lv_obj_move_foreground(ui_ButtonRight);

    /* ---- right column ---- */
    lv_obj_set_size(ui_PanelRight, rightW, 470);
    lv_obj_align(ui_PanelRight, LV_ALIGN_RIGHT_MID, -5, 0);

    /* info box when OpenSky access is missing: centre on radar */
    lv_obj_align(ui_DialogConfigReq, LV_ALIGN_CENTER, (leftW - rightW - 5) / 2, 0);

    lv_timer_create(StatusTimerCb, 1000, NULL);
}

static void TranslateWifiScreen(void)
{
    lv_label_set_text(ui_WifiHeader, TR("WLAN auswaehlen", "Select WiFi network"));
    lv_label_set_text(ui_Label6, TR("Verbinden", "Connect"));
    lv_label_set_text(ui_Label4, TR("Passwort fuer", "Password for"));
    lv_label_set_text(ui_wifiName, "-");
    lv_label_set_text(ui_wifiStatus, TR("Kein WLAN gewaehlt", "No WiFi selected"));
    lv_textarea_set_placeholder_text(ui_wifiPassword, TR("Passwort", "Password"));
}

void Extras_InitUI(void)
{
    Extras_LoadSettings();
    /* title: "by <name>" (set on the web page) */
    ApplyOwnerLabel();

    /* hint shown while OpenSky access is missing */
    lv_label_set_text(ui_Label5, TR("OpenSky-Zugang fehlt", "OpenSky access missing"));
    lv_label_set_text(ui_Label3,
                      TR("Warte auf WLAN-Verbindung ...", "Waiting for WiFi connection ..."));

    /* position no longer on the main page */
    lv_obj_add_flag(ui_ContainerCard3, LV_OBJ_FLAG_HIDDEN);

    BuildRightPanel();
    BuildMainLayout();
    BuildSettingsScreen();
    TranslateWifiScreen();
}

/* ------------------------------------------------------------------ */
/* Locate via WiFi                                                       */
/* ------------------------------------------------------------------ */

static volatile bool geoRunning = false;

static void GeoStatus(const char *txt, bool enableButton)
{
    if (lvgl_port_lock(-1))
    {
        if (lblGeoStatus)
            lv_label_set_text(lblGeoStatus, txt);
        if (btnGeo)
        {
            if (enableButton)
                lv_obj_clear_state(btnGeo, LV_STATE_DISABLED);
            else
                lv_obj_add_state(btnGeo, LV_STATE_DISABLED);
        }
        lvgl_port_unlock();
    }
}

static bool GeoBeaconDb(float *lat, float *lon, int *accuracy, char *buf)
{
    wifi_scan_config_t sc = {
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };

    if (esp_wifi_scan_start(&sc, true) != ESP_OK)
    {
        ESP_LOGW(TAG, "scan failed");
        return false;
    }

    uint16_t n = 20;
    wifi_ap_record_t *aps = calloc(n, sizeof(wifi_ap_record_t));
    if (!aps)
        return false;
    esp_wifi_scan_get_ap_records(&n, aps);

    cJSON *root = cJSON_CreateObject();
    /* no guessing from the internet address: that is often far off */
    cJSON_AddBoolToObject(root, "considerIp", false);
    cJSON_AddStringToObject(root, "fallbacks", "none");
    cJSON *arr = cJSON_AddArrayToObject(root, "wifiAccessPoints");
    int used = 0;

    for (int i = 0; i < n; i++)
    {
        /* networks with "_nomap" in the name must not be used */
        if (strstr((char *)aps[i].ssid, "_nomap"))
            continue;
        char mac[18];
        snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
                 aps[i].bssid[0], aps[i].bssid[1], aps[i].bssid[2],
                 aps[i].bssid[3], aps[i].bssid[4], aps[i].bssid[5]);
        cJSON *ap = cJSON_CreateObject();
        cJSON_AddStringToObject(ap, "macAddress", mac);
        cJSON_AddNumberToObject(ap, "signalStrength", aps[i].rssi);
        cJSON_AddItemToArray(arr, ap);
        used++;
    }
    free(aps);

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body)
        return false;

    ESP_LOGI(TAG, "beaconDB request with %d networks", used);
    int st = HttpRequest("https://api.beacondb.net/v1/geolocate", body, buf, HTTP_BUF_SIZE);
    free(body);
    ESP_LOGI(TAG, "beaconDB -> %d %s", st, buf);

    if (st != 200)
        return false;

    bool ok = false;
    cJSON *r = cJSON_Parse(buf);
    if (r)
    {
        cJSON *loc = cJSON_GetObjectItem(r, "location");
        cJSON *la = cJSON_GetObjectItem(loc, "lat");
        cJSON *lo = cJSON_GetObjectItem(loc, "lng");
        cJSON *ac = cJSON_GetObjectItem(r, "accuracy");
        if (cJSON_IsNumber(la) && cJSON_IsNumber(lo))
        {
            *lat = la->valuedouble;
            *lon = lo->valuedouble;
            *accuracy = cJSON_IsNumber(ac) ? (int)ac->valuedouble : -1;
            /* more than 3 km off is not a WiFi fix */
            ok = (*accuracy >= 0 && *accuracy <= 3000);
        }
        cJSON_Delete(r);
    }
    return ok;
}

__attribute__((unused)) static bool GeoIp(float *lat, float *lon, char *city, size_t citySize, char *buf)
{
    int st = HttpRequest("http://ip-api.com/json/?fields=status,lat,lon,city",
                         NULL, buf, HTTP_BUF_SIZE);
    ESP_LOGI(TAG, "ip-api -> %d %s", st, buf);
    if (st != 200)
        return false;

    bool ok = false;
    cJSON *r = cJSON_Parse(buf);
    if (r)
    {
        const char *s = JStr(r, "status");
        cJSON *la = cJSON_GetObjectItem(r, "lat");
        cJSON *lo = cJSON_GetObjectItem(r, "lon");
        if (s && strcmp(s, "success") == 0 &&
            cJSON_IsNumber(la) && cJSON_IsNumber(lo))
        {
            *lat = la->valuedouble;
            *lon = lo->valuedouble;
            const char *c = JStr(r, "city");
            ToAscii(c ? c : "", city, citySize);
            ok = true;
        }
        cJSON_Delete(r);
    }
    return ok;
}

static void GeoTask(void *arg)
{
    char *buf = heap_caps_malloc(HTTP_BUF_SIZE, MALLOC_CAP_SPIRAM);
    float lat = 0, lon = 0;
    int acc = -1;
    char city[48] = "";
    char msg[160];

    GeoStatus(TR("Suche Standort ueber das WLAN ...", "Locating via WiFi ..."), false);

    bool ok = buf && GeoBeaconDb(&lat, &lon, &acc, buf);

    if (ok)
    {
        if (acc > 0)
            snprintf(msg, sizeof(msg),
                     TR("Standort ueber WLAN gefunden (Genauigkeit ca. %d m).",
                        "Position found via WiFi (accuracy approx. %d m)."), acc);
        else
            snprintf(msg, sizeof(msg), "%s", TR("Standort ueber WLAN gefunden.", "Position found via WiFi."));
    }
    else
    {
        snprintf(msg, sizeof(msg),
                 "%s", TR("Die WLANs hier sind dem Ortungsdienst nicht bekannt. "
                          "Standort unveraendert - bitte 'Manuell' oder 'Home' nutzen.",
                          "The WiFi networks here are unknown to the location service. "
                          "Position unchanged - please use 'Edit' or 'Home'."));
    }

    if (ok)
        SetRadarSettings(lat, lon, GetRadarRange());

    GeoStatus(msg, true);

    free(buf);
    geoRunning = false;
    vTaskDelete(NULL);
}

void Extras_LocateViaWifi(void)
{
    if (geoRunning)
        return;
    geoRunning = true;
    if (xTaskCreatePinnedToCore(GeoTask, "GeoTask", 12288, NULL, 4, NULL, 0) != pdPASS)
        geoRunning = false;
}

/* ------------------------------------------------------------------ */

void Extras_Start(void)
{
    EnsureNetMutex();

    if (!fiMutex)
        fiMutex = xSemaphoreCreateMutex();

    if (!fiCache)
        fiCache = heap_caps_calloc(FI_CACHE_SIZE, sizeof(FlightInfo), MALLOC_CAP_SPIRAM);

    if (!fiTask && fiCache)
        xTaskCreatePinnedToCore(FlightInfoTask, "FlightInfo", 12288, NULL, 4, &fiTask, 0);
}
