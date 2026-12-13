#include "webserver.h"

#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"

#include "nvs.h"
#include "nvs_flash.h"

#include "cJSON.h"
#include "esp_ota_ops.h"
#include "esp_app_format.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl_port.h"
#include "extras.h"
#include "opensky_client.h"

static const char *TAG = "WEBSERVER";

#define OPENSKY_NAMESPACE "opensky"

static bool SaveCredentials(
    const char *clientId,
    const char *clientSecret)
{
    nvs_handle_t handle;

    esp_err_t err =
        nvs_open(
            OPENSKY_NAMESPACE,
            NVS_READWRITE,
            &handle);

    ESP_LOGI(
        TAG,
        "nvs_open=%s",
        esp_err_to_name(err));

    if (err != ESP_OK)
    {
        return false;
    }

    err = nvs_set_str(
        handle,
        "client_id",
        clientId);

    ESP_LOGI(
        TAG,
        "nvs_set_str(client_id)=%s",
        esp_err_to_name(err));

    err = nvs_set_str(
        handle,
        "client_secret",
        clientSecret);

    ESP_LOGI(
        TAG,
        "nvs_set_str(client_secret)=%s",
        esp_err_to_name(err));

    err = nvs_commit(handle);

    ESP_LOGI(
        TAG,
        "nvs_commit=%s",
        esp_err_to_name(err));

    nvs_close(handle);

    return err == ESP_OK;
}

static esp_err_t UploadHandler(
    httpd_req_t *req)
{
    int totalLen = req->content_len;

    if (totalLen <= 0 || totalLen > 2048)
    {
        httpd_resp_send_err(
            req,
            HTTPD_500_INTERNAL_SERVER_ERROR,
            "Invalid file");

        return ESP_FAIL;
    }

    char *buffer = malloc(totalLen + 1);

    if (!buffer)
    {
        httpd_resp_send_err(
            req,
            HTTPD_500_INTERNAL_SERVER_ERROR,
            "Out of memory");

        return ESP_FAIL;
    }

    int received = 0;

    while (received < totalLen)
    {
        int ret = httpd_req_recv(
            req,
            buffer + received,
            totalLen - received);

        if (ret <= 0)
        {
            free(buffer);

            httpd_resp_send_err(
                req,
                HTTPD_500_INTERNAL_SERVER_ERROR,
                "Receive failed");

            return ESP_FAIL;
        }

        received += ret;
    }

    buffer[received] = '\0';

    ESP_LOGI(TAG, "Received:\n%s", buffer);

    cJSON *root = cJSON_Parse(buffer);

    free(buffer);

    if (!root)
    {
        httpd_resp_send(
            req,
            "Invalid JSON",
            HTTPD_RESP_USE_STRLEN);

        return ESP_FAIL;
    }

    cJSON *clientId =
        cJSON_GetObjectItem(
            root,
            "clientId");

    cJSON *clientSecret =
        cJSON_GetObjectItem(
            root,
            "clientSecret");

    if (!cJSON_IsString(clientId) ||
        !cJSON_IsString(clientSecret))
    {
        cJSON_Delete(root);

        httpd_resp_send(
            req,
            "Missing clientId/clientSecret",
            HTTPD_RESP_USE_STRLEN);

        return ESP_FAIL;
    }

    SaveCredentials(
        clientId->valuestring,
        clientSecret->valuestring);

    cJSON_Delete(root);

    httpd_resp_send(
        req,
        TR("Gespeichert! Das Geraet startet neu.", "Saved! The device restarts."),
        HTTPD_RESP_USE_STRLEN);

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();

    return ESP_OK;
}


/* ------------------------------------------------------------------ */
/* Web page                                                             */
/* ------------------------------------------------------------------ */

static const char PAGE_HEAD[] =
"<!DOCTYPE html><html><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>Flight Radar</title><style>"
"body{font-family:system-ui,Arial,sans-serif;background:#0a1024;color:#e8ecf5;margin:0;padding:24px}"
"main{max-width:640px;margin:auto}h1{color:#08ff00;margin:0 0 4px}"
".sub{color:#9aa0b5;margin:0 0 24px}"
".card{background:#1a2140;border-radius:12px;padding:20px;margin-bottom:20px}"
"h2{margin:0 0 12px;font-size:20px}"
"#drop{border:2px dashed #4a5584;border-radius:10px;padding:32px 12px;text-align:center;cursor:pointer;color:#c5cbe0}"
"#drop.over{border-color:#08ff00;background:#14203f}"
"button{background:#2196f3;color:#fff;border:0;border-radius:8px;padding:14px 22px;font-size:17px;cursor:pointer;margin-top:14px;width:100%}"
"button:disabled{background:#4a5584;cursor:default}"
"progress{width:100%;height:18px;margin-top:14px}"
"#msg{margin-top:12px;font-weight:600}.ok{color:#08ff00}.err{color:#ff5a5a}"
"small{color:#9aa0b5}"
"</style></head><body><main>"
"<h1>Flight Radar</h1>";

static const char PAGE_BODY[] =
"<div class='card'><h2>Firmware-Update</h2>"
"<div id='drop'>Update-Datei hier hineinziehen<br>oder hier klicken zum Ausw&auml;hlen"
"<br><small>(Dateiname endet auf <b>UPDATE.bin</b>)</small></div>"
"<input type='file' id='fw' accept='.bin' hidden>"
"<button id='go' disabled>Update starten</button>"
"<progress id='bar' value='0' max='100' hidden></progress>"
"<div id='msg'></div></div>"

"<div class='card'><h2>OpenSky-Zugangsdaten</h2>"
"<p><small>Nur n&ouml;tig beim ersten Einrichten: die Datei <b>credentials.json</b> "
"von opensky-network.org ausw&auml;hlen.</small></p>"
"<input type='file' id='cred' accept='.json'>"
"<button id='credgo'>Zugangsdaten hochladen</button>"
"<div id='credmsg'></div></div>"

"<script>"
"const drop=document.getElementById('drop'),fw=document.getElementById('fw'),"
"go=document.getElementById('go'),bar=document.getElementById('bar'),msg=document.getElementById('msg');"
"let file=null;"
"function pick(f){if(!f)return;file=f;drop.innerHTML='Ausgew&auml;hlt: <b>'+f.name+'</b><br><small>'+(f.size/1048576).toFixed(2)+' MB</small>';"
"msg.textContent='';msg.className='';go.disabled=false;}"
"drop.onclick=()=>fw.click();fw.onchange=()=>pick(fw.files[0]);"
"['dragenter','dragover'].forEach(e=>drop.addEventListener(e,ev=>{ev.preventDefault();drop.classList.add('over')}));"
"['dragleave','drop'].forEach(e=>drop.addEventListener(e,ev=>{ev.preventDefault();drop.classList.remove('over')}));"
"drop.addEventListener('drop',ev=>pick(ev.dataTransfer.files[0]));"
"go.onclick=()=>{if(!file)return;go.disabled=true;bar.hidden=false;bar.value=0;"
"msg.className='';msg.textContent='Update läuft – Gerät nicht ausschalten ...';"
"const x=new XMLHttpRequest();x.open('POST','/update');"
"x.upload.onprogress=e=>{if(e.lengthComputable)bar.value=e.loaded/e.total*100};"
"x.onload=()=>{if(x.status==200){bar.value=100;msg.className='ok';"
"msg.textContent='Fertig! Das Gerät startet neu. Diese Seite kann geschlossen werden.'}"
"else{msg.className='err';msg.textContent=x.responseText||'Fehler beim Update';go.disabled=false}};"
"x.onerror=()=>{msg.className='err';msg.textContent='Verbindung unterbrochen. Bitte nochmal versuchen.';go.disabled=false};"
"x.send(file);};"
"document.getElementById('credgo').onclick=async()=>{"
"const f=document.getElementById('cred').files[0];const m=document.getElementById('credmsg');"
"if(!f){m.textContent='Bitte zuerst die Datei auswählen.';return;}"
"const r=await fetch('/upload',{method:'POST',headers:{'Content-Type':'application/json'},body:await f.text()});"
"m.textContent=await r.text();};"
"</script></main></body></html>";

static const char PAGE_BODY_EN[] =
"<div class='card'><h2>Firmware update</h2>"
"<div id='drop'>Drop the update file here<br>or click to choose it"
"<br><small>(file name ends with <b>UPDATE.bin</b>)</small></div>"
"<input type='file' id='fw' accept='.bin' hidden>"
"<button id='go' disabled>Start update</button>"
"<progress id='bar' value='0' max='100' hidden></progress>"
"<div id='msg'></div></div>"

"<div class='card'><h2>OpenSky credentials</h2>"
"<p><small>Only needed for the first setup: choose the file <b>credentials.json</b> "
"from opensky-network.org.</small></p>"
"<input type='file' id='cred' accept='.json'>"
"<button id='credgo'>Upload credentials</button>"
"<div id='credmsg'></div></div>"

"<script>"
"const drop=document.getElementById('drop'),fw=document.getElementById('fw'),"
"go=document.getElementById('go'),bar=document.getElementById('bar'),msg=document.getElementById('msg');"
"let file=null;"
"function pick(f){if(!f)return;file=f;drop.innerHTML='Selected: <b>'+f.name+'</b><br><small>'+(f.size/1048576).toFixed(2)+' MB</small>';"
"msg.textContent='';msg.className='';go.disabled=false;}"
"drop.onclick=()=>fw.click();fw.onchange=()=>pick(fw.files[0]);"
"['dragenter','dragover'].forEach(e=>drop.addEventListener(e,ev=>{ev.preventDefault();drop.classList.add('over')}));"
"['dragleave','drop'].forEach(e=>drop.addEventListener(e,ev=>{ev.preventDefault();drop.classList.remove('over')}));"
"drop.addEventListener('drop',ev=>pick(ev.dataTransfer.files[0]));"
"go.onclick=()=>{if(!file)return;go.disabled=true;bar.hidden=false;bar.value=0;"
"msg.className='';msg.textContent='Updating – do not switch off the device ...';"
"const x=new XMLHttpRequest();x.open('POST','/update');"
"x.upload.onprogress=e=>{if(e.lengthComputable)bar.value=e.loaded/e.total*100};"
"x.onload=()=>{if(x.status==200){bar.value=100;msg.className='ok';"
"msg.textContent='Done! The device restarts. You can close this page.'}"
"else{msg.className='err';msg.textContent=x.responseText||'Update failed';go.disabled=false}};"
"x.onerror=()=>{msg.className='err';msg.textContent='Connection lost. Please try again.';go.disabled=false};"
"x.send(file);};"
"document.getElementById('credgo').onclick=async()=>{"
"const f=document.getElementById('cred').files[0];const m=document.getElementById('credmsg');"
"if(!f){m.textContent='Please choose the file first.';return;}"
"const r=await fetch('/upload',{method:'POST',headers:{'Content-Type':'application/json'},body:await f.text()});"
"m.textContent=await r.text();};"
"</script></main></body></html>";


static esp_err_t RootHandler(
    httpd_req_t *req)
{
    char sub[160];
    const char *owner = Extras_GetOwner();

    snprintf(
        sub,
        sizeof(sub),
        "<p class='sub'>by %s &middot; Version %s &middot; OpenSky: %s</p>",
        owner[0] ? owner : "Tech Talkies",
        Extras_Version(),
        OpenSky_HasCredentials() ? TR("eingerichtet", "configured")
                                 : TR("<b>fehlt</b>", "<b>missing</b>"));

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(req, PAGE_HEAD);
    httpd_resp_sendstr_chunk(req, sub);

    /* name shown on the display under "Flight Radar" */
    char nameCard[1200];
    snprintf(
        nameCard,
        sizeof(nameCard),
        "<div class='card'><h2>%s</h2>"
        "<p><small>%s</small></p>"
        "<input id='owner' maxlength='20' value='%s' placeholder='Tech Talkies' "
        "style='width:100%%;box-sizing:border-box;padding:12px;font-size:17px;border-radius:8px;border:1px solid #4a5584;background:#0a1024;color:#e8ecf5'>"
        "<button id='ownergo'>%s</button><div id='ownermsg'></div></div>"
        "<script>document.getElementById('ownergo').onclick=async()=>{"
        "const r=await fetch('/name',{method:'POST',body:document.getElementById('owner').value});"
        "document.getElementById('ownermsg').textContent=await r.text();};</script>",
        TR("Name auf dem Bildschirm", "Name on the display"),
        TR("Erscheint unter &quot;Flight Radar&quot; als &quot;by ...&quot;. Leer lassen f&uuml;r &quot;by Tech Talkies&quot;.",
           "Shown under &quot;Flight Radar&quot; as &quot;by ...&quot;. Leave empty for &quot;by Tech Talkies&quot;."),
        owner,
        TR("Name speichern", "Save name"));
    httpd_resp_sendstr_chunk(req, nameCard);
    httpd_resp_sendstr_chunk(req, Extras_IsGerman() ? PAGE_BODY : PAGE_BODY_EN);
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t NameHandler(
    httpd_req_t *req)
{
    char buf[64];
    int len = req->content_len;

    if (len < 0 || len > (int)sizeof(buf) - 1)
    {
        httpd_resp_sendstr(req, TR("Name zu lang.", "Name too long."));
        return ESP_OK;
    }

    int got = 0;
    while (got < len)
    {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r <= 0)
            break;
        got += r;
    }
    buf[got] = 0;

    Extras_SetOwner(buf);

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, TR("Gespeichert.", "Saved."));
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Firmware update (OTA)                                                */
/* ------------------------------------------------------------------ */

static void ShowOverlaySafe(const char *txt)
{
    if (lvgl_port_lock(1000))
    {
        Extras_ShowOverlay(txt);
        lvgl_port_unlock();
    }
}

static esp_err_t UpdateFail(httpd_req_t *req, const char *text)
{
    ESP_LOGE(TAG, "OTA: %s", text);
    ShowOverlaySafe(NULL);
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, text);
    return ESP_OK;
}

static esp_err_t UpdateHandler(
    httpd_req_t *req)
{
    const esp_partition_t *part =
        esp_ota_get_next_update_partition(NULL);

    if (!part)
        return UpdateFail(req, TR("Kein Update-Speicher gefunden. Bitte einmal die Erstinstallation per USB machen.", "No update partition found. Please do the first installation via USB once."));

    int total = req->content_len;

    if (total <= 0 || total > (int)part->size)
        return UpdateFail(req, TR("Die Datei ist zu gross oder leer.", "The file is too large or empty."));

    char *buf = malloc(4096);
    if (!buf)
        return UpdateFail(req, TR("Kein Speicher frei.", "Not enough memory."));

    esp_ota_handle_t ota = 0;
    bool begun = false;
    int received = 0;
    int lastPct = -1;

    ShowOverlaySafe(TR("Update wird installiert ...\nBitte nicht ausschalten.", "Installing update ...\nDo not switch off."));

    while (received < total)
    {
        int want = total - received;
        if (want > 4096)
            want = 4096;

        int r = httpd_req_recv(req, buf, want);

        if (r == HTTPD_SOCK_ERR_TIMEOUT)
            continue;

        if (r <= 0)
        {
            if (begun)
                esp_ota_abort(ota);
            free(buf);
            return UpdateFail(req, TR("Verbindung unterbrochen.", "Connection lost."));
        }

        if (!begun)
        {
            /* Check this is an app image (not the USB install file) */
            const uint32_t *magic =
                (const uint32_t *)(buf +
                                   sizeof(esp_image_header_t) +
                                   sizeof(esp_image_segment_header_t));

            if (r < 64 ||
                (uint8_t)buf[0] != 0xE9 ||
                *magic != ESP_APP_DESC_MAGIC_WORD)
            {
                free(buf);
                return UpdateFail(req,
                    TR("Falsche Datei. Bitte die Datei mit 'UPDATE' im Namen nehmen "
                       "(nicht die USB-Datei).",
                       "Wrong file. Please use the file with 'UPDATE' in its name "
                       "(not the USB file)."));
            }

            if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK)
            {
                free(buf);
                return UpdateFail(req, TR("Update konnte nicht gestartet werden.", "The update could not be started."));
            }
            begun = true;
        }

        if (esp_ota_write(ota, buf, r) != ESP_OK)
        {
            esp_ota_abort(ota);
            free(buf);
            return UpdateFail(req, TR("Fehler beim Schreiben.", "Write error."));
        }

        received += r;

        int pct = (int)((int64_t)received * 100 / total);
        if (pct / 10 != lastPct / 10)
        {
            lastPct = pct;
            char t[96];
            snprintf(t, sizeof(t),
                     TR("Update wird installiert ... %d %%\nBitte nicht ausschalten.",
                        "Installing update ... %d %%\nDo not switch off."), pct);
            ShowOverlaySafe(t);
        }
    }

    free(buf);

    if (esp_ota_end(ota) != ESP_OK)
        return UpdateFail(req, TR("Die Datei ist beschaedigt oder passt nicht zu diesem Geraet.", "The file is damaged or does not fit this device."));

    if (esp_ota_set_boot_partition(part) != ESP_OK)
        return UpdateFail(req, TR("Update konnte nicht aktiviert werden.", "The update could not be activated."));

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, "OK");

    ShowOverlaySafe(TR("Update fertig!\nNeustart ...", "Update done!\nRestarting ..."));
    ESP_LOGI(TAG, "OTA done, restarting");

    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
    return ESP_OK;
}

esp_err_t StartWebServer(void)
{
    httpd_config_t config =
        HTTPD_DEFAULT_CONFIG();

    config.stack_size = 8192;
    config.recv_wait_timeout = 15;
    config.send_wait_timeout = 15;

    httpd_handle_t server = NULL;

    if (httpd_start(
            &server,
            &config) != ESP_OK)
    {
        return ESP_FAIL;
    }

    httpd_uri_t root_uri =
        {
            .uri = "/",
            .method = HTTP_GET,
            .handler = RootHandler,
            .user_ctx = NULL};

    httpd_uri_t upload_uri =
        {
            .uri = "/upload",
            .method = HTTP_POST,
            .handler = UploadHandler,
            .user_ctx = NULL};

    httpd_uri_t update_uri =
        {
            .uri = "/update",
            .method = HTTP_POST,
            .handler = UpdateHandler,
            .user_ctx = NULL};

    httpd_register_uri_handler(server, &root_uri);
    httpd_register_uri_handler(server, &upload_uri);
    httpd_register_uri_handler(server, &update_uri);

    httpd_uri_t name_uri =
        {
            .uri = "/name",
            .method = HTTP_POST,
            .handler = NameHandler,
            .user_ctx = NULL};
    httpd_register_uri_handler(server, &name_uri);

    ESP_LOGI(
        TAG,
        "Web server started");

    return ESP_OK;
}
