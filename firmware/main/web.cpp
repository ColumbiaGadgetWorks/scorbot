#include "web.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "api.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "logbuf.h"
#include "net.h"
#include "ota.h"

static const char* TAG = "web";

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

namespace {
App* g_app = nullptr;
httpd_handle_t g_server = nullptr;

struct Locked {
  Locked() { xSemaphoreTake(g_app->lock, portMAX_DELAY); }
  ~Locked() { xSemaphoreGive(g_app->lock); }
};

using JsonPtr = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

const char* ResetReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_EXT: return "reset button";
    case ESP_RST_SW: return "software (settings or update)";
    case ESP_RST_PANIC: return "crash (panic)";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT: return "brownout (supply dipped)";
    default: return "unknown";
  }
}

HwInfo Hw() {
  HwInfo hw;
  hw.expander = g_app->hal->hasExpander();
  hw.adc[0] = g_app->hal->hasAdc(0);
  hw.adc[1] = g_app->hal->hasAdc(1);
  hw.uptime_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000);
  hw.reset = ResetReason();
  net::Fill(hw);
  return hw;
}

esp_err_t SendJson(httpd_req_t* req, cJSON* j) {
  char* s = cJSON_PrintUnformatted(j);
  cJSON_Delete(j);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t r = httpd_resp_sendstr(req, s ? s : "{}");
  cJSON_free(s);
  return r;
}

esp_err_t SendError(httpd_req_t* req, const char* status, const char* msg) {
  httpd_resp_set_status(req, status);
  cJSON* j = cJSON_CreateObject();
  cJSON_AddBoolToObject(j, "ok", false);
  cJSON_AddStringToObject(j, "error", msg);
  return SendJson(req, j);
}

// A browser names the page a request comes from. Only the controller's own page
// may command it: otherwise any website open on this network could move the arm.
// Scripts send no Origin and are not affected.
bool SameOrigin(httpd_req_t* req) {
  if (httpd_req_get_hdr_value_len(req, "Origin") == 0) return true;
  char origin[128] = "", host[112] = "";
  if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) != ESP_OK ||
      httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK)
    return false;
  const char* sep = std::strstr(origin, "://");
  return sep && std::strcmp(sep + 3, host) == 0;
}

bool Authorized(httpd_req_t* req) {
  if (!SameOrigin(req)) return false;
  if (g_app->net->api_key.empty()) return true;
  char key[65] = "";
  return httpd_req_get_hdr_value_str(req, "X-API-Key", key, sizeof(key)) == ESP_OK && g_app->net->api_key == key;
}

// Reads a JSON body (max 8 KB).
cJSON* ReadBody(httpd_req_t* req) {
  const size_t len = req->content_len;
  if (len == 0 || len > 8192) return nullptr;
  std::string buf(len, '\0');
  size_t got = 0;
  while (got < len) {
    int r = httpd_req_recv(req, buf.data() + got, len - got);
    if (r <= 0) return nullptr;
    got += r;
  }
  return cJSON_Parse(buf.c_str());
}

void SaveRobotConfig() {
  scorbot::RobotConfig copy;
  {
    Locked l;
    copy = *g_app->cfg;
  }
  settings::SaveRobot(copy);
}

cJSON* RunCommand(const cJSON* msg) {
  cJSON* reply = cJSON_CreateObject();
  bool changed = false;
  {
    Locked l;
    api::Command(*g_app->robot, *g_app->cfg, msg, reply, &changed);
  }
  if (changed) SaveRobotConfig();
  return reply;
}

// ---- handlers -------------------------------------------------------------
esp_err_t Index(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

esp_err_t GetLog(httpd_req_t* req) {
  const std::string text = logbuf::Text();
  httpd_resp_set_type(req, "text/plain; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, text.data(), text.size());
}

esp_err_t GetState(httpd_req_t* req) {
  cJSON* j;
  {
    HwInfo hw = Hw();
    Locked l;
    j = api::State(*g_app->robot, *g_app->cfg, hw);
  }
  return SendJson(req, j);
}

esp_err_t PostCmd(httpd_req_t* req) {
  if (!Authorized(req)) return SendError(req, "401 Unauthorized", "bad or missing X-API-Key");
  JsonPtr msg(ReadBody(req), cJSON_Delete);
  if (!msg) return SendError(req, "400 Bad Request", "body must be JSON");
  return SendJson(req, RunCommand(msg.get()));
}

esp_err_t GetConfig(httpd_req_t* req) {
  cJSON* j;
  {
    Locked l;
    j = settings::RobotToJson(*g_app->cfg);
  }
  return SendJson(req, j);
}

esp_err_t PostConfig(httpd_req_t* req) {
  if (!Authorized(req)) return SendError(req, "401 Unauthorized", "bad or missing X-API-Key");
  JsonPtr msg(ReadBody(req), cJSON_Delete);
  if (!msg) return SendError(req, "400 Bad Request", "body must be JSON");
  {
    Locked l;
    const scorbot::RobotConfig before = *g_app->cfg;
    settings::RobotFromJson(msg.get(), *g_app->cfg);
    g_app->robot->configEdited(before);
  }
  SaveRobotConfig();
  return GetConfig(req);
}

esp_err_t GetTeach(httpd_req_t* req) {
  std::string s = settings::LoadTeach();
  if (s.empty()) s = "{\"points\":[],\"programs\":[]}";
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, s.data(), s.size());
}

esp_err_t PostTeach(httpd_req_t* req) {
  if (!Authorized(req)) return SendError(req, "401 Unauthorized", "bad or missing X-API-Key");
  JsonPtr msg(ReadBody(req), cJSON_Delete);
  if (!msg || !cJSON_IsObject(msg.get())) return SendError(req, "400 Bad Request", "body must be a JSON object under 8 KB");
  char* s = cJSON_PrintUnformatted(msg.get());
  const bool ok = s && settings::SaveTeach(s);
  cJSON_free(s);
  cJSON* r = cJSON_CreateObject();
  cJSON_AddBoolToObject(r, "ok", ok);
  if (!ok) cJSON_AddStringToObject(r, "error", "could not save (controller storage full?)");
  return SendJson(req, r);
}

esp_err_t GetWifi(httpd_req_t* req) { return SendJson(req, settings::NetToJson(*g_app->net, false)); }

void RebootSoon(void*) {
  vTaskDelay(pdMS_TO_TICKS(800));
  esp_restart();
}

esp_err_t PostWifi(httpd_req_t* req) {
  if (!Authorized(req)) return SendError(req, "401 Unauthorized", "bad or missing X-API-Key");
  JsonPtr msg(ReadBody(req), cJSON_Delete);
  if (!msg) return SendError(req, "400 Bad Request", "body must be JSON");
  settings::NetFromJson(msg.get(), *g_app->net);
  settings::SaveNet(*g_app->net);
  cJSON* j = cJSON_CreateObject();
  cJSON_AddBoolToObject(j, "ok", true);
  cJSON_AddStringToObject(j, "note", "saved; rebooting to apply");
  SendJson(req, j);
  xTaskCreate(RebootSoon, "reboot", 2048, nullptr, 1, nullptr);
  return ESP_OK;
}

esp_err_t PostReboot(httpd_req_t* req) {
  if (!Authorized(req)) return SendError(req, "401 Unauthorized", "bad or missing X-API-Key");
  {
    Locked l;
    g_app->robot->disable();
  }
  cJSON* j = cJSON_CreateObject();
  cJSON_AddBoolToObject(j, "ok", true);
  SendJson(req, j);
  xTaskCreate(RebootSoon, "reboot", 2048, nullptr, 1, nullptr);
  return ESP_OK;
}

// ---- firmware update ------------------------------------------------------
void DisableRobot() {
  Locked l;
  g_app->robot->disable();
}

esp_err_t GetOta(httpd_req_t* req) { return SendJson(req, ota::Status()); }

esp_err_t PostOtaCheck(httpd_req_t* req) {
  if (!Authorized(req)) return SendError(req, "401 Unauthorized", "bad or missing X-API-Key");
  ota::StartCheck();
  return SendJson(req, ota::Status());
}

esp_err_t PostOtaInstall(httpd_req_t* req) {
  if (!Authorized(req)) return SendError(req, "401 Unauthorized", "bad or missing X-API-Key");
  DisableRobot();  // motors off for the whole update
  ota::StartInstall();
  return SendJson(req, ota::Status());
}

esp_err_t PostOtaUpload(httpd_req_t* req) {
  if (!Authorized(req)) return SendError(req, "401 Unauthorized", "bad or missing X-API-Key");
  if (req->content_len < 64 * 1024) return SendError(req, "400 Bad Request", "send the scorbot_controller.bin app image");
  DisableRobot();
  const char* error = "";
  if (ota::ReceiveUpload(req, &error) != ESP_OK) return SendError(req, "400 Bad Request", error);
  return SendJson(req, ota::Status());
}

// WebSocket: commands in, {"t":"reply",...} out; state is pushed by Broadcaster.
esp_err_t Ws(httpd_req_t* req) {
  if (req->method == HTTP_GET) return SameOrigin(req) ? ESP_OK : ESP_FAIL;  // handshake; failing closes the socket
  httpd_ws_frame_t f = {};
  f.type = HTTPD_WS_TYPE_TEXT;
  if (httpd_ws_recv_frame(req, &f, 0) != ESP_OK) return ESP_FAIL;
  if (f.len == 0 || f.len > 4096) return ESP_OK;
  std::string buf(f.len + 1, '\0');
  f.payload = reinterpret_cast<uint8_t*>(buf.data());
  if (httpd_ws_recv_frame(req, &f, f.len) != ESP_OK) return ESP_FAIL;
  if (f.type != HTTPD_WS_TYPE_TEXT) return ESP_OK;
  JsonPtr msg(cJSON_Parse(buf.c_str()), cJSON_Delete);
  if (!msg) return ESP_OK;

  cJSON* reply;
  const cJSON* key = cJSON_GetObjectItemCaseSensitive(msg.get(), "key");
  if (!g_app->net->api_key.empty() && !(cJSON_IsString(key) && g_app->net->api_key == key->valuestring)) {
    reply = cJSON_CreateObject();
    cJSON_AddBoolToObject(reply, "ok", false);
    cJSON_AddStringToObject(reply, "error", "bad or missing API key");
  } else {
    reply = RunCommand(msg.get());
  }
  cJSON_AddStringToObject(reply, "t", "reply");
  const cJSON* id = cJSON_GetObjectItemCaseSensitive(msg.get(), "id");
  if (cJSON_IsNumber(id)) cJSON_AddNumberToObject(reply, "id", id->valuedouble);
  char* s = cJSON_PrintUnformatted(reply);
  cJSON_Delete(reply);
  httpd_ws_frame_t out = {};
  out.type = HTTPD_WS_TYPE_TEXT;
  out.payload = reinterpret_cast<uint8_t*>(s);
  out.len = std::strlen(s);
  esp_err_t r = httpd_ws_send_frame(req, &out);
  cJSON_free(s);
  return r;
}

// Captive portal: anything unknown goes to the UI.
esp_err_t NotFound(httpd_req_t* req, httpd_err_code_t) {
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "/");
  return httpd_resp_send(req, nullptr, 0);
}

// Pushes to WebSocket clients run on the HTTP server's own task (queued with
// httpd_queue_work), never on the broadcaster's. Command replies are sent on
// that task too, so two frames can never be written to one socket at the same
// time: interleaved bytes corrupt the stream and the browser drops the link.
struct Push {
  bool binary;
  size_t len;
  uint8_t data[];
};
std::atomic<int> g_pushes{0};  // queued, not yet sent

void SendPush(void* arg) {
  Push* p = static_cast<Push*>(arg);
  size_t n = 8;
  int fds[8];
  if (httpd_get_client_list(g_server, &n, fds) == ESP_OK) {
    for (size_t i = 0; i < n; ++i) {
      if (httpd_ws_get_fd_info(g_server, fds[i]) != HTTPD_WS_CLIENT_WEBSOCKET) continue;
      httpd_ws_frame_t f = {};
      f.type = p->binary ? HTTPD_WS_TYPE_BINARY : HTTPD_WS_TYPE_TEXT;
      f.payload = p->data;
      f.len = p->len;
      if (httpd_ws_send_frame_async(g_server, fds[i], &f) != ESP_OK) {
        ESP_LOGW(TAG, "ws send to socket %d failed: closing it", fds[i]);
        httpd_sess_trigger_close(g_server, fds[i]);
      }
    }
  }
  std::free(p);
  --g_pushes;
}

// Queues one frame for every WebSocket client. Returns false (frame dropped)
// if the server is still busy with earlier ones, e.g. a client on weak WiFi.
bool QueuePush(const void* data, size_t len, bool binary, int max_queued) {
  if (g_pushes.load() >= max_queued) return false;
  Push* p = static_cast<Push*>(std::malloc(sizeof(Push) + len));
  if (!p) return false;
  p->binary = binary;
  p->len = len;
  std::memcpy(p->data, data, len);
  ++g_pushes;
  if (httpd_queue_work(g_server, SendPush, p) != ESP_OK) {
    std::free(p);
    --g_pushes;
    return false;
  }
  return true;
}

// The parts of the state frame that are events: a change is pushed at once.
struct EventKey {
  uint8_t mode, flags, homed, calibrated, sw, sw_on, sw_off;
  int8_t busy;
  char fault[sizeof(wire::Live::fault)], phase[sizeof(wire::Live::phase)];
};
EventKey KeyOf(const wire::Live& l) {
  EventKey k;
  std::memset(&k, 0, sizeof(k));
  k.mode = l.mode;
  k.flags = l.flags;
  k.homed = l.homed;
  k.calibrated = l.calibrated;
  k.sw = l.sw;
  k.sw_on = l.sw_on;
  k.sw_off = l.sw_off;
  k.busy = l.busy;
  std::strncpy(k.fault, l.fault, sizeof(k.fault) - 1);
  std::strncpy(k.phase, l.phase, sizeof(k.phase) - 1);
  return k;
}

// /ws push: a binary wire::Live frame when something happens (mode, fault,
// switch, homed... changed, e.g. a move finished or was stopped) and otherwise
// every 500 ms (200 ms during motor/encoder/switch tests) to carry positions
// the UI didn't cause, such as joints turned by hand. Between frames the UI
// predicts accepted moves and jogs itself, so a late or lost frame costs
// nothing. Plus the slow-changing {"t":"info"} JSON only when it changes.
// Under the lock we only copy plain structs; JSON is built after releasing it,
// so the 1 kHz control loop never waits on cJSON.
void Broadcaster(void*) {
  static wire::Live live;
  static InfoSnapshot snap;
  std::string last_info;
  int known[8] = {}, n_known = 0;
  uint8_t last_mode = 0xff, last_logged_mode = 0xff;
  int8_t last_busy = -2;
  uint32_t dropped = 0;
  bool info_owed = false;  // a new client hasn't had the info yet
  bool live_owed = false;  // an event frame couldn't be queued: retry
  EventKey last_key = {};
  TickType_t last_push = 0;
  TickType_t last = xTaskGetTickCount();
  for (uint32_t tick = 0;; ++tick) {
    vTaskDelayUntil(&last, pdMS_TO_TICKS(50));  // look for events at 20 Hz
    size_t n = 8;
    int fds[8], ws[8], n_ws = 0;
    if (httpd_get_client_list(g_server, &n, fds) != ESP_OK) continue;
    bool new_client = false;
    for (size_t i = 0; i < n; ++i) {
      if (httpd_ws_get_fd_info(g_server, fds[i]) != HTTPD_WS_CLIENT_WEBSOCKET) continue;
      ws[n_ws++] = fds[i];
      new_client |= std::find(known, known + n_known, fds[i]) == known + n_known;
    }
    if (n_ws != n_known) ESP_LOGI(TAG, "web clients: %d (was %d)", n_ws, n_known);
    std::copy(ws, ws + n_ws, known);
    n_known = n_ws;
    if (n_ws == 0) {
      last_info.clear();
      continue;
    }
    const HwInfo hw = Hw();
    bool info_due = new_client || info_owed || tick % 10 == 0;  // re-check the info at 2 Hz
    {
      Locked l;
      api::FillLive(*g_app->robot, *g_app->cfg, hw, &live);
      // a job step finished or the mode changed: results may be new, send them now
      info_due |= live.mode != last_mode || live.busy != last_busy;
      if (info_due) api::Snapshot(*g_app->robot, &snap);
    }
    last_mode = live.mode;
    last_busy = live.busy;

    if (live.mode != last_logged_mode) {
      ESP_LOGI(TAG, "mode %u%s%s", live.mode, live.fault[0] ? ": " : "", live.fault);
      last_logged_mode = live.mode;
    }
    const EventKey key = KeyOf(live);
    const bool event = new_client || live_owed || std::memcmp(&key, &last_key, sizeof(key)) != 0;
    const uint32_t period_ms = live.mode == static_cast<uint8_t>(scorbot::Mode::kTest) ? 200 : 500;
    const TickType_t now = xTaskGetTickCount();
    if (event || now - last_push >= pdMS_TO_TICKS(period_ms)) {
      // Never let a backlog build up behind a slow client: if the server is
      // still busy, skip this frame (an event is retried on the next tick).
      if (QueuePush(&live, sizeof(live), true, 2)) {
        last_push = now;
        last_key = key;
        live_owed = false;
      } else {
        live_owed = event;
        if (++dropped % 20 == 1)
          ESP_LOGW(TAG, "web link slow: skipped %u state frames", static_cast<unsigned>(dropped));
      }
    }

    if (!info_due) continue;
    cJSON* j = api::Info(snap, hw);
    char* s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (!s) continue;
    // Info must arrive: if it can't be queued now, it is retried next time.
    if (new_client || info_owed || last_info != s) {
      info_owed = !QueuePush(s, std::strlen(s), false, 4);
      if (!info_owed) last_info = s;
    }
    cJSON_free(s);
  }
}

void Add(const char* uri, httpd_method_t m, esp_err_t (*h)(httpd_req_t*), bool ws = false) {
  httpd_uri_t u = {};
  u.uri = uri;
  u.method = m;
  u.handler = h;
  u.is_websocket = ws;
  httpd_register_uri_handler(g_server, &u);
}

}  // namespace

namespace web {

void Start(App* app) {
  g_app = app;
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.max_uri_handlers = 20;
  cfg.lru_purge_enable = true;
  cfg.stack_size = 8192;
  cfg.core_id = 0;
  cfg.max_open_sockets = 7;
  // A client that stops reading (WiFi gone) must not hold up the server task
  // for long: every push and reply goes through it.
  cfg.send_wait_timeout = 2;
  if (httpd_start(&g_server, &cfg) != ESP_OK) {
    ESP_LOGE(TAG, "HTTP server failed to start");
    return;
  }
  Add("/", HTTP_GET, Index);
  Add("/api/state", HTTP_GET, GetState);
  Add("/api/log", HTTP_GET, GetLog);
  Add("/api/cmd", HTTP_POST, PostCmd);
  Add("/api/config", HTTP_GET, GetConfig);
  Add("/api/config", HTTP_POST, PostConfig);
  Add("/api/teach", HTTP_GET, GetTeach);
  Add("/api/teach", HTTP_POST, PostTeach);
  Add("/api/wifi", HTTP_GET, GetWifi);
  Add("/api/wifi", HTTP_POST, PostWifi);
  Add("/api/reboot", HTTP_POST, PostReboot);
  Add("/api/ota", HTTP_GET, GetOta);
  Add("/api/ota/check", HTTP_POST, PostOtaCheck);
  Add("/api/ota/install", HTTP_POST, PostOtaInstall);
  Add("/api/ota/upload", HTTP_POST, PostOtaUpload);
  Add("/ws", HTTP_GET, Ws, true);
  httpd_register_err_handler(g_server, HTTPD_404_NOT_FOUND, NotFound);
  xTaskCreatePinnedToCore(Broadcaster, "ws_tx", 6144, nullptr, 4, nullptr, 0);
  ESP_LOGI(TAG, "web UI ready");
}

}  // namespace web
