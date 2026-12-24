// er6_web.c — minimal READ-ONLY diagnostics HTTP server for the ER6-Setup SoftAP.
// Only GET routes are registered: / (static page), /api/status, /api/log (ER6LOG export),
// /api/diag (latest in-RAM raw probe snapshot). There are NO write or control endpoints.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_http_server.h"
#include "er6_web.h"
#include "er6_log_esp.h"

static const char *TAG = "er6-web";

static const char RO_INDEX_HTML[] =
    "<!doctype html>\n"
    "<html lang=\"zh-CN\">\n"
    "<head>\n"
    "<meta charset=\"utf-8\">\n"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n"
    "<title>ER6 安装器 · 只读日志</title>\n"
    "<style>\n"
    "body{font-family:system-ui,-apple-system,\"Segoe UI\",Roboto,sans-serif;margin:0;padding:16px;background:#f4f6f8;color:#182026;line-height:1.45}\n"
    "h1{font-size:20px;margin:0 0 4px}\n"
    "h2{font-size:16px;margin:20px 0 6px}\n"
    ".hint{color:#5c7080;font-size:13px;margin:0 0 12px}\n"
    "button{font-size:16px;padding:10px 16px;margin:0 8px 8px 0;border:1px solid #2d72d2;border-radius:6px;background:#2d72d2;color:#fff}\n"
    "button.secondary{background:#fff;color:#2d72d2}\n"
    "pre{white-space:pre-wrap;word-break:break-word;background:#fff;border:1px solid #d8e1e8;border-radius:6px;padding:10px;margin:0;font:13px/1.42 ui-monospace,SFMono-Regular,Consolas,monospace}\n"
    "#msg{min-height:1.4em;color:#1c6e42;font-size:13px}\n"
    "</style>\n"
    "</head>\n"
    "<body>\n"
    "<h1>ER6 安装器 · 只读日志</h1>\n"
    "<p class=\"hint\">纯只读页面：只能查看状态、诊断和 Flash 日志，不能安装或修改任何设置。无需外网；手机连接 ER6-Setup 后打开 http://192.168.4.1/。</p>\n"
    "<button id=\"refresh\">刷新</button><button id=\"copy\" class=\"secondary\">复制全部</button>\n"
    "<p id=\"msg\"></p>\n"
    "<h2>当前状态</h2><pre id=\"status\">加载中…</pre>\n"
    "<h2>诊断快照（原始探针结果）</h2><pre id=\"diag\">加载中…</pre>\n"
    "<h2>Flash 持久日志</h2><pre id=\"log\">加载中…</pre>\n"
    "<script>\n"
    "(function(){\n"
    "  var $=function(id){return document.getElementById(id);};\n"
    "  var cache={status:'',diag:'',log:''};\n"
    "  function loadOne(name,url){\n"
    "    return fetch(url,{cache:'no-store'}).then(function(r){\n"
    "      return r.text().then(function(t){ if(!r.ok) t='[HTTP '+r.status+']\\n'+t; cache[name]=t; $(name).textContent=t; });\n"
    "    }).catch(function(e){ cache[name]='[读取失败] '+e; $(name).textContent=cache[name]; });\n"
    "  }\n"
    "  function refresh(){\n"
    "    $('msg').textContent='刷新中…';\n"
    "    Promise.all([loadOne('status','/api/status'),loadOne('diag','/api/diag'),loadOne('log','/api/log')]).then(function(){\n"
    "      $('msg').textContent='已刷新 '+new Date().toLocaleTimeString();\n"
    "    });\n"
    "  }\n"
    "  $('refresh').addEventListener('click',refresh);\n"
    "  $('copy').addEventListener('click',function(){\n"
    "    var text='=== STATUS ===\\n'+cache.status+'\\n=== DIAG ===\\n'+cache.diag+'\\n=== FLASH LOG ===\\n'+cache.log+'\\n';\n"
    "    function fallback(){ var t=document.createElement('textarea'); t.value=text; document.body.appendChild(t); t.select(); var ok=false; try{ok=document.execCommand('copy');}catch(e){} document.body.removeChild(t); $('msg').textContent=ok?'已复制全部文本':'复制失败，请手动长按选择文本'; }\n"
    "    if(navigator.clipboard && navigator.clipboard.writeText){ navigator.clipboard.writeText(text).then(function(){$('msg').textContent='已复制全部文本';},fallback); } else fallback();\n"
    "  });\n"
    "  refresh();\n"
    "})();\n"
    "</script>\n"
    "</body>\n"
    "</html>";

static esp_err_t ro_send(httpd_req_t *req, const char *status, const char *ctype, const char *body, size_t len) {
    if (status) httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, ctype);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    return httpd_resp_send(req, body ? body : "", (ssize_t)len);
}

static esp_err_t h_ro_index(httpd_req_t *req) {
    return ro_send(req, NULL, "text/html; charset=utf-8", RO_INDEX_HTML, sizeof(RO_INDEX_HTML) - 1);
}

static esp_err_t h_ro_status(httpd_req_t *req) {
    char body[768];
    er6_live_status_text(body, sizeof(body));
    return ro_send(req, NULL, "text/plain; charset=utf-8", body, strlen(body));
}

static esp_err_t h_ro_diag(httpd_req_t *req) {
    static char body[ER6_DIAG_MAX + 1];
    size_t n = er6_diag_copy(body, sizeof(body));
    if (n == 0) {
        static const char empty[] = "尚无诊断快照：安装器还没有连到车机开始只读预检。\n";
        return ro_send(req, NULL, "text/plain; charset=utf-8", empty, sizeof(empty) - 1);
    }
    return ro_send(req, NULL, "text/plain; charset=utf-8", body, n);
}

static esp_err_t h_ro_log(httpd_req_t *req) {
    if (!er6_log_esp_ready()) {
        static const char msg[] = "flash log partition unavailable\n";
        return ro_send(req, "503 Service Unavailable", "text/plain; charset=utf-8", msg, sizeof(msg) - 1);
    }
    char *out = NULL; size_t out_len = 0;
    er6_log_err_t e = er6_log_esp_read_render("export", 0, &out, &out_len);
    if (e != ER6_LOG_OK) {
        free(out);
        const char *status = "500 Internal Server Error";
        const char *msg = "flash log read failed\n";
        if (e == ER6_LOG_ERR_NOT_FOUND) { status = "404 Not Found"; msg = "no retained flash log records\n"; }
        else if (e == ER6_LOG_ERR_NOMEM) msg = "out of memory reading flash log\n";
        else if (e == ER6_LOG_ERR_INVALID) { status = "503 Service Unavailable"; msg = "flash log unavailable\n"; }
        return ro_send(req, status, "text/plain; charset=utf-8", msg, strlen(msg));
    }
    esp_err_t r = ro_send(req, NULL, "text/plain; charset=utf-8", out, out_len);
    free(out);
    return r;
}

esp_err_t er6_web_start(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 10240;
    cfg.max_uri_handlers = 6;
    cfg.lru_purge_enable = true;
    httpd_handle_t srv = NULL;
    esp_err_t e = httpd_start(&srv, &cfg);
    if (e != ESP_OK) { ESP_LOGE(TAG, "httpd_start failed (%s)", esp_err_to_name(e)); return e; }
    // READ-ONLY contract: every route is HTTP_GET; never add POST/write handlers here.
    const httpd_uri_t routes[] = {
        { .uri = "/",           .method = HTTP_GET, .handler = h_ro_index,  .user_ctx = NULL },
        { .uri = "/api/status", .method = HTTP_GET, .handler = h_ro_status, .user_ctx = NULL },
        { .uri = "/api/log",    .method = HTTP_GET, .handler = h_ro_log,    .user_ctx = NULL },
        { .uri = "/api/diag",   .method = HTTP_GET, .handler = h_ro_diag,   .user_ctx = NULL },
    };
    esp_err_t first_err = ESP_OK;
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        esp_err_t re = httpd_register_uri_handler(srv, &routes[i]);
        if (re != ESP_OK) { ESP_LOGE(TAG, "register %s failed (%s)", routes[i].uri, esp_err_to_name(re)); if (first_err == ESP_OK) first_err = re; }
    }
    ESP_LOGI(TAG, "read-only HTTP diagnostics on http://192.168.4.1/ (GET only: /, /api/status, /api/log, /api/diag)");
    return first_err;
}
