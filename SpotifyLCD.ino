#include <WiFi.h>
#include <WebServer.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <U8g2_for_Adafruit_GFX.h>
#include <TJpg_Decoder.h>
#include <mbedtls/base64.h>
#include <math.h>
#include <time.h>
#include <esp_system.h>

const char* WIFI_SSID="No Network Found";
const char* WIFI_PASSWORD="kc17jivansh";
const char* SPOTIFY_CLIENT_ID="80814ea011134db2bf22e2bbc50c266e";
const char* SPOTIFY_CLIENT_SECRET="91e0cd4128e44816b92c87f2a4dfc156";
const char* SPOTIFY_REDIRECT_URI="http://127.0.0.1:8888/callback";
const long UTC_OFFSET_SECONDS=19800;
const bool TIME_24H=true;
const uint8_t TFT_TAB=INITR_BLACKTAB;
const bool TFT_INVERT=false;
const uint32_t TFT_SPI_HZ=8000000;
const bool ART_BYTE_SWAP=false;
const uint32_t POLL_INTERVAL_MS=2000;
const uint32_t FRAME_MS=33;
const size_t MAX_ART_BYTES=60000;

const int PIN_TFT_CS=5;
const int PIN_TFT_DC=16;
const int PIN_TFT_RST=17;
const int BUTTON_PIN=0;

const int SCR_W=128;
const int SCR_H=160;
const int ART_SIZE=75;
const int ART_X=(SCR_W - ART_SIZE) / 2;
const int ART_Y=14;
const int ART_RAD=8;
const int TITLE_Y=93;
const int TITLE_H=17;
const int ARTIST_Y=110;
const int ARTIST_H=11;
const int TEXT_W=120;
const int BAR_Y=123;
const int TIME_Y=128;
const int DOCK_Y=137;
const int DOCK_H=21;
const int CTRL_Y=147;

const uint16_t C_BLACK=0x0000;
const uint16_t C_WHITE=0xFFFF;
const uint16_t C_LIGHT=0xC618;
const uint16_t C_ICON=0xDEFB;
const uint16_t C_GREEN=0x1EEC;
const uint16_t C_BLUE=0x2D7F;

const int btnX[5]={17, 41, 64, 86, 110};

struct PlayerState {
  bool active=false;
  bool playing=false;
  bool shuffle=false;
  uint8_t repeatMode=0;
  int volume=0;
  bool phone=false;
  uint32_t progressMs=0;
  uint32_t durationMs=0;
  uint32_t fetchedAt=0;
  String trackId;
  String title;
  String artist;
  String album;
  String note1;
  String note2;
};

enum Command { CMD_PLAYPAUSE=1, CMD_NEXT, CMD_PREV, CMD_SHUFFLE, CMD_REPEAT };

Adafruit_ST7735 tft(PIN_TFT_CS, PIN_TFT_DC, PIN_TFT_RST);
GFXcanvas16* fb=nullptr;
GFXcanvas16* titleCanvas=nullptr;
GFXcanvas16* artistCanvas=nullptr;
U8G2_FOR_ADAFRUIT_GFX txt;
U8G2_FOR_ADAFRUIT_GFX bootTxt;

struct Marquee {
  String text;
  int w=0;
  bool scroll=false;
  bool dirty=true;
  int drawnOff=-1;
  uint32_t epoch=0;
};

Marquee titleLine;
Marquee artistLine;
uint16_t* FB=nullptr;

Preferences prefs;
SemaphoreHandle_t stateMutex;
QueueHandle_t cmdQueue;
PlayerState sharedState;
volatile uint32_t stateVersion=0;
uint8_t* artBuf=nullptr;
size_t artLen=0;
volatile bool artNew=false;

String accessToken;
String refreshToken;
uint32_t tokenExpiresAt=0;
WiFiClientSecure apiClient;
HTTPClient apiHttp;

PlayerState ui;
bool uiActive=false;
uint32_t seenVersion=0;
int fxIdx=-1;
uint32_t fxStart=0;
uint32_t lastFrame=0;

uint8_t gradRow[SCR_H][3];
uint8_t blobCol[3][3];
bool gradDirty=true;
float tintR=30;
float tintG=150;
float tintB=70;
float tgtR=30;
float tgtG=150;
float tgtB=70;

uint16_t* artBmp[2]={nullptr, nullptr};
String artSmallUrl;
bool artHas[2]={false, false};
int artCur=0;
int artPrev=1;
uint32_t artFadeStart=0;
uint16_t* decodeTarget=nullptr;
uint8_t insetTab[ART_SIZE];
uint8_t blobLut[65];

String sanitize(const char* s) {
  String out;
  const uint8_t* p=(const uint8_t*)s;
  while (*p) {
    if (*p < 0x80) {
      out+=(char)*p;
      p++;
    } else if (p[0]==0xE2 && p[1]==0x80 && p[2]) {
      switch (p[2]) {
        case 0x98:
        case 0x99:
          out+='\'';
          break;
        case 0x9C:
        case 0x9D:
          out+='"';
          break;
        case 0x93:
        case 0x94:
          out+='-';
          break;
        case 0xA6:
          out+="...";
          break;
        default:
          out+='?';
      }
      p+=3;
    } else {
      out+='?';
      p++;
      while ((*p & 0xC0)==0x80) p++;
    }
  }
  return out;
}

String urlEncode(const String& s) {
  String o;
  char b[4];
  for (size_t i=0; i < s.length(); i++) {
    char c=s[i];
    if (isalnum((unsigned char)c) || c=='-' || c=='_' || c=='.' || c=='~') {
      o+=c;
    } else {
      snprintf(b, sizeof(b), "%%%02X", (unsigned char)c);
      o+=b;
    }
  }
  return o;
}

void fmtTime(uint32_t ms, char* buf) {
  uint32_t sec=ms / 1000;
  uint32_t m=sec / 60;
  if (m > 99) m=99;
  snprintf(buf, 8, "%lu:%02lu", (unsigned long)m, (unsigned long)(sec % 60));
}

bool getTimeString(char* buf) {
  time_t now=time(nullptr);
  if (now < 1700000000) {
    strcpy(buf, "--:--");
    return false;
  }
  struct tm t;
  localtime_r(&now, &t);
  if (TIME_24H) {
    snprintf(buf, 8, "%02d:%02d", t.tm_hour, t.tm_min);
  } else {
    int h=t.tm_hour % 12;
    if (h==0) h=12;
    snprintf(buf, 8, "%d:%02d", h, t.tm_min);
  }
  return true;
}

int wifiBars() {
  if (WiFi.status() != WL_CONNECTED) return 0;
  int r=WiFi.RSSI();
  if (r > -55) return 4;
  if (r > -65) return 3;
  if (r > -75) return 2;
  if (r > -85) return 1;
  return 0;
}

String basicAuth() {
  String raw=String(SPOTIFY_CLIENT_ID) + ":" + String(SPOTIFY_CLIENT_SECRET);
  unsigned char out[200];
  size_t olen=0;
  if (mbedtls_base64_encode(out, sizeof(out), &olen, (const unsigned char*)raw.c_str(), raw.length()) != 0) return "";
  String s;
  s.reserve(olen);
  for (size_t i=0; i < olen; i++) s+=(char)out[i];
  return s;
}

bool tokenRequest(const String& body, String& access, String& refresh, int& expires) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  if (!http.begin(client, "https://accounts.spotify.com/api/token")) return false;
  http.addHeader("Authorization", "Basic " + basicAuth());
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  http.setTimeout(10000);
  int code=http.POST(body);
  if (code != 200) {
    Serial.printf("Token request failed: %d\n", code);
    http.end();
    return false;
  }
  String payload=http.getString();
  http.end();
  JsonDocument doc;
  if (deserializeJson(doc, payload)) return false;
  access=String(doc["access_token"] | "");
  refresh=String(doc["refresh_token"] | "");
  expires=doc["expires_in"] | 3600;
  return access.length() > 0;
}

bool ensureToken() {
  bool needs=accessToken.length()==0 || (int32_t)(millis() - tokenExpiresAt) >= 0;
  if (!needs) return true;
  String a;
  String r;
  int e=0;
  if (!tokenRequest("grant_type=refresh_token&refresh_token=" + refreshToken, a, r, e)) return false;
  accessToken=a;
  tokenExpiresAt=millis() + (uint32_t)(e > 120 ? e - 60 : 60) * 1000UL;
  if (r.length() > 0 && r != refreshToken) {
    refreshToken=r;
    prefs.putString("rt", r);
  }
  return true;
}

int apiRequest(const char* method, const String& url, String* bodyOut) {
  for (int attempt=0; attempt < 3; attempt++) {
    if (!ensureToken()) return -1;
    apiHttp.setReuse(true);
    apiHttp.setTimeout(6000);
    if (!apiHttp.begin(apiClient, url)) {
      apiClient.stop();
      continue;
    }
    apiHttp.addHeader("Authorization", "Bearer " + accessToken);
    int code=0;
    if (strcmp(method, "GET")==0) {
      code=apiHttp.GET();
    } else {
      apiHttp.addHeader("Content-Length", "0");
      code=apiHttp.sendRequest(method, (uint8_t*)nullptr, 0);
    }
    if (code==200 && bodyOut) *bodyOut=apiHttp.getString();
    else if (code >= 400) apiHttp.getString();
    apiHttp.end();
    if (code < 0) {
      apiClient.stop();
      continue;
    }
    if (code==401) {
      accessToken="";
      continue;
    }
    return code;
  }
  return -1;
}

void setNote(PlayerState& s, const char* a, const char* b) {
  s=PlayerState();
  s.note1=a;
  s.note2=b;
}

void parsePlayer(JsonDocument& doc, PlayerState& out, String& artUrl) {
  out=PlayerState();
  artUrl="";
  JsonObject item=doc["item"];
  if (item.isNull()) {
    const char* type=doc["currently_playing_type"] | "";
    if (strcmp(type, "ad")==0) setNote(out, "Advertisement", "Music resumes soon");
    else if (strcmp(type, "episode")==0) setNote(out, "Podcast playing", "Not shown here");
    else setNote(out, "Nothing playing", "Play a song on phone");
    return;
  }
  out.active=true;
  out.playing=doc["is_playing"] | false;
  out.shuffle=doc["shuffle_state"] | false;
  const char* rs=doc["repeat_state"] | "off";
  out.repeatMode=strcmp(rs, "track")==0 ? 2 : (strcmp(rs, "context")==0 ? 1 : 0);
  out.progressMs=doc["progress_ms"] | 0;
  out.durationMs=item["duration_ms"] | 0;
  out.volume=doc["device"]["volume_percent"] | 0;
  out.phone=strcmp(doc["device"]["type"] | "", "Smartphone")==0;
  out.trackId=String(item["id"] | "");
  out.title=sanitize(item["name"] | "");
  out.album=sanitize(item["album"]["name"] | "");
  String names;
  for (JsonObject a : item["artists"].as<JsonArray>()) {
    if (names.length()) names+=", ";
    names+=sanitize(a["name"] | "");
  }
  out.artist=names;
  out.fetchedAt=millis();
  
  const char* fallback="";
  for (JsonObject im : item["album"]["images"].as<JsonArray>()) {
    const char* u=im["url"] | "";
    if (!u[0]) continue;
    fallback=u;
    if ((im["width"] | 0)==300) {
      artUrl=u;
      break;
    }
  }
  if (artUrl.length()==0) artUrl=fallback;
  artSmallUrl="";
  for (JsonObject im : item["album"]["images"].as<JsonArray>()) {
    if ((im["width"] | 0)==64) artSmallUrl=String(im["url"] | "");
  }
}

int pollPlayer(PlayerState& out, String& artUrl) {
  static JsonDocument filter;
  static bool built=false;
  if (!built) {
    filter["is_playing"]=true;
    filter["shuffle_state"]=true;
    filter["repeat_state"]=true;
    filter["progress_ms"]=true;
    filter["currently_playing_type"]=true;
    filter["device"]["volume_percent"]=true;
    filter["device"]["type"]=true;
    filter["item"]["id"]=true;
    filter["item"]["name"]=true;
    filter["item"]["duration_ms"]=true;
    filter["item"]["artists"][0]["name"]=true;
    filter["item"]["album"]["name"]=true;
    filter["item"]["album"]["images"][0]["url"]=true;
    filter["item"]["album"]["images"][0]["width"]=true;
    built=true;
  }
  String body;
  int code=apiRequest("GET", "https://api.spotify.com/v1/me/player", &body);
  if (code != 200) return code;
  JsonDocument doc;
  if (deserializeJson(doc, body, DeserializationOption::Filter(filter))) return -2;
  parsePlayer(doc, out, artUrl);
  return 200;
}

bool downloadArt(const String& url, uint8_t** outBuf, size_t* outLen) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  if (!http.begin(client, url)) return false;
  http.useHTTP10(true);
  http.setTimeout(8000);
  int code=http.GET();
  int len=http.getSize();
  Serial.printf("Art: code %d len %d\n", code, len);
  if (code != 200 || len <= 0 || (size_t)len > MAX_ART_BYTES) {
    http.end();
    return false;
  }
  uint8_t* buf=(uint8_t*)malloc(len);
  if (!buf) {
    http.end();
    return false;
  }
  WiFiClient* s=http.getStreamPtr();
  int got=0;
  uint32_t last=millis();
  while (got < len && millis() - last < 6000) {
    int avail=s->available();
    if (avail > 0) {
      got+=s->readBytes(buf + got, min(avail, len - got));
      last=millis();
    } else if (!s->connected()) {
      break;
    } else {
      vTaskDelay(2);
    }
  }
  http.end();
  if (got != len) {
    free(buf);
    return false;
  }
  *outBuf=buf;
  *outLen=(size_t)len;
  return true;
}

void publishState(const PlayerState& s) {
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  sharedState=s;
  stateVersion=stateVersion + 1;
  xSemaphoreGive(stateMutex);
}

void publishArt(uint8_t* buf, size_t len) {
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  if (artBuf) free(artBuf);
  artBuf=buf;
  artLen=len;
  artNew=true;
  xSemaphoreGive(stateMutex);
}

void runCommand(int cmd, const PlayerState& s) {
  const String base="https://api.spotify.com/v1/me/player";
  int code=0;
  if (cmd==CMD_PLAYPAUSE) {
    code=apiRequest("PUT", base + (s.playing ? "/pause" : "/play"), nullptr);
  } else if (cmd==CMD_NEXT) {
    code=apiRequest("POST", base + "/next", nullptr);
  } else if (cmd==CMD_PREV) {
    code=apiRequest("POST", base + "/previous", nullptr);
  } else if (cmd==CMD_SHUFFLE) {
    code=apiRequest("PUT", base + "/shuffle?state=" + (s.shuffle ? "false" : "true"), nullptr);
  } else if (cmd==CMD_REPEAT) {
    const char* next=s.repeatMode==0 ? "context" : (s.repeatMode==1 ? "track" : "off");
    code=apiRequest("PUT", base + "/repeat?state=" + next, nullptr);
  }
  Serial.printf("Command %d returned %d\n", cmd, code);
}

void syncArt(const PlayerState& cur, const String& artUrl, String& artTrackId, int& artTries) {
  if (cur.trackId==artTrackId) return;
  if (artUrl.length()==0) {
    publishArt(nullptr, 0);
    artTrackId=cur.trackId;
    return;
  }
  uint8_t* b=nullptr;
  size_t l=0;
  apiClient.stop();
  if (downloadArt(artUrl, &b, &l) || (artSmallUrl.length() > 0 && downloadArt(artSmallUrl, &b, &l))) {
    publishArt(b, l);
    artTrackId=cur.trackId;
    artTries=0;
  } else if (++artTries >= 3) {
    publishArt(nullptr, 0);
    artTrackId=cur.trackId;
    artTries=0;
  }
}

void netTask(void* param) {
  apiClient.setInsecure();
  PlayerState cur;
  String artTrackId;
  int artTries=0;
  int errCount=0;
  bool pollNow=true;
  bool offline=false;
  uint32_t offlineSince=0;
  uint32_t lastPoll=0;
  for (;;) {
    int cmd=0;
    bool got=xQueueReceive(cmdQueue, &cmd, pdMS_TO_TICKS(150))==pdTRUE;
    if (WiFi.status() != WL_CONNECTED) {
      if (!offline) {
        offline=true;
        offlineSince=millis();
        apiClient.stop();
        setNote(cur, "WiFi disconnected", "Reconnecting");
        artTrackId="";
        publishState(cur);
      } else if (millis() - offlineSince > 15000) {
        WiFi.disconnect();
        WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
        offlineSince=millis();
      }
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (offline) {
      offline=false;
      pollNow=true;
    }
    if (got) {
      runCommand(cmd, cur);
      vTaskDelay(pdMS_TO_TICKS(250));
      pollNow=true;
    }
    if (!pollNow && millis() - lastPoll < POLL_INTERVAL_MS) continue;
    pollNow=false;
    PlayerState next;
    String artUrl;
    int code=pollPlayer(next, artUrl);
    lastPoll=millis();
    if (code==200) {
      errCount=0;
      cur=next;
      if (!cur.active) artTrackId="";
      publishState(cur);
      if (cur.active) syncArt(cur, artUrl, artTrackId, artTries);
    } else if (code==204) {
      errCount=0;
      setNote(cur, "Nothing playing", "Play a song on phone");
      artTrackId="";
      publishState(cur);
    } else {
      errCount++;
      if (code==429) vTaskDelay(pdMS_TO_TICKS(10000));
      if (errCount >= 5 || !cur.active) {
        char detail[24];
        if (code < 0) strcpy(detail, "Check WiFi or login");
        else snprintf(detail, sizeof(detail), "HTTP %d", code);
        setNote(cur, "Spotify error", detail);
        publishState(cur);
      }
    }
  }
}

uint16_t pack565(int r, int g, int b) {
  r=constrain(r, 0, 255);
  g=constrain(g, 0, 255);
  b=constrain(b, 0, 255);
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}

inline uint16_t blend565(uint16_t fg, uint16_t bg, uint8_t alpha) {
  uint32_t a=((uint32_t)alpha + 4) >> 3;
  if (a > 32) a=32;
  uint32_t f=(fg | ((uint32_t)fg << 16)) & 0x07E0F81FUL;
  uint32_t b=(bg | ((uint32_t)bg << 16)) & 0x07E0F81FUL;
  uint32_t r=((((f - b) * a) >> 5) + b) & 0x07E0F81FUL;
  return (uint16_t)(r | (r >> 16));
}

inline void blendPx(int x, int y, uint16_t c, uint8_t a) {
  if ((unsigned)x >= (unsigned)SCR_W || (unsigned)y >= (unsigned)SCR_H) return;
  uint16_t* p=&FB[y * SCR_W + x];
  *p=blend565(c, *p, a);
}

void blendDisc(int cx, int cy, int rad, uint16_t col, uint8_t a) {
  int r2=rad * rad + rad;
  for (int y=cy - rad; y <= cy + rad; y++) {
    for (int x=cx - rad; x <= cx + rad; x++) {
      int dx=x - cx;
      int dy=y - cy;
      if (dx * dx + dy * dy <= r2) blendPx(x, y, col, a);
    }
  }
}

void shadowRR(int x, int y, int w, int h, int r, uint8_t a) {
  int cx0=x + r;
  int cx1=x + w - 1 - r;
  int cy0=y + r;
  int cy1=y + h - 1 - r;
  int outer=r * r + r;
  for (int py=y; py < y + h; py++) {
    int dy=py < cy0 ? py - cy0 : (py > cy1 ? py - cy1 : 0);
    for (int px=x; px < x + w; px++) {
      int dx=px < cx0 ? px - cx0 : (px > cx1 ? px - cx1 : 0);
      if (dx * dx + dy * dy <= outer) blendPx(px, py, C_BLACK, a);
    }
  }
}

void glass(int x, int y, int w, int h, int r, uint8_t fillA, uint8_t sheenA, uint8_t rimA) {
  int cx0=x + r;
  int cx1=x + w - 1 - r;
  int cy0=y + r;
  int cy1=y + h - 1 - r;
  int outer=r * r + r;
  int inner=(r - 1) * (r - 1) + (r - 1);
  int half=h / 2;
  int shadeStart=h * 2 / 3;
  for (int py=y; py < y + h; py++) {
    if (py < 0 || py >= SCR_H) continue;
    int dy=py < cy0 ? py - cy0 : (py > cy1 ? py - cy1 : 0);
    int rel=py - y;
    int shade=rel > shadeStart ? 14 * (rel - shadeStart) / (h / 3 + 1) : 0;
    for (int px=x; px < x + w; px++) {
      if (px < 0 || px >= SCR_W) continue;
      int dx=px < cx0 ? px - cx0 : (px > cx1 ? px - cx1 : 0);
      int d2=dx * dx + dy * dy;
      if (d2 > outer) continue;
      uint16_t* p=&FB[py * SCR_W + px];
      uint16_t c=*p;
      if (fillA) c=blend565(C_WHITE, c, fillA);
      if (sheenA && rel < half) {
        int sa=sheenA * (half - rel) / half;
        c=blend565(C_WHITE, c, sa * (w - (px - x) / 2) / w);
      }
      if (shade) c=blend565(C_BLACK, c, shade);
      if (rimA && d2 > inner) {
        float len=sqrtf((float)d2);
        float dot=-(dx + dy) / len * 0.7071f;
        float k=0.30f + 0.70f * (dot > 0 ? dot : 0) + 0.25f * (dot < 0 ? -dot : 0);
        int ra=(int)(rimA * k);
        c=blend565(C_WHITE, c, ra > 255 ? 255 : ra);
      }
      *p=c;
    }
  }
}

void initTables() {
  for (int i=0; i <= 64; i++) {
    float v=1.0f - i / 64.0f;
    blobLut[i]=(uint8_t)(255.0f * v * v);
  }
  for (int y=0; y < ART_SIZE; y++) {
    int ry=y < ART_SIZE - 1 - y ? y : ART_SIZE - 1 - y;
    if (ry >= ART_RAD) {
      insetTab[y]=0;
      continue;
    }
    float dy=ART_RAD - ry - 0.5f;
    float dxm=sqrtf((float)(ART_RAD * ART_RAD) - dy * dy);
    insetTab[y]=(uint8_t)(ART_RAD - (int)(dxm + 0.5f));
  }
}

void setTint(float r, float g, float b) {
  tgtR=r;
  tgtG=g;
  tgtB=b;
}

void hsvToRgb(float h, float s, float v, uint8_t* out) {
  while (h < 0) h+=360.0f;
  while (h >= 360.0f) h-=360.0f;
  float c=v * s;
  float hp=h / 60.0f;
  float x=c * (1.0f - fabsf(fmodf(hp, 2.0f) - 1.0f));
  float r=0;
  float g=0;
  float b=0;
  if (hp < 1) { r=c; g=x; }
  else if (hp < 2) { r=x; g=c; }
  else if (hp < 3) { g=c; b=x; }
  else if (hp < 4) { g=x; b=c; }
  else if (hp < 5) { r=x; b=c; }
  else { r=c; b=x; }
  float m=v - c;
  out[0]=(uint8_t)((r + m) * 255.0f);
  out[1]=(uint8_t)((g + m) * 255.0f);
  out[2]=(uint8_t)((b + m) * 255.0f);
}

void buildPalette(float r, float g, float b) {
  float mx=max(r, max(g, b));
  float mn=min(r, min(g, b));
  float d=mx - mn;
  float h=230.0f;
  float sat=mx > 1.0f ? d / mx : 0.0f;
  if (d > 1.0f) {
    if (mx==r) h=60.0f * fmodf((g - b) / d, 6.0f);
    else if (mx==g) h=60.0f * ((b - r) / d + 2.0f);
    else h=60.0f * ((r - g) / d + 4.0f);
  }
  float s=sat < 0.12f ? 0.35f : 0.92f;
  for (int y=0; y < SCR_H; y++) {
    float t=(float)y / (SCR_H - 1);
    hsvToRgb(h + 10.0f * t, s, 0.46f - 0.36f * t, gradRow[y]);
  }
  hsvToRgb(h, s, 0.95f, blobCol[0]);
  hsvToRgb(h, s * 0.20f, 0.85f, blobCol[1]);
  hsvToRgb(h + 10.0f, s, 0.65f, blobCol[2]);
}

void stepTint() {
  float dr=tgtR - tintR;
  float dg=tgtG - tintG;
  float db=tgtB - tintB;
  bool close=fabsf(dr) < 0.5f && fabsf(dg) < 0.5f && fabsf(db) < 0.5f;
  if (close) {
    if (!gradDirty) return;
    tintR=tgtR;
    tintG=tgtG;
    tintB=tgtB;
    gradDirty=false;
  } else {
    tintR+=dr * 0.10f;
    tintG+=dg * 0.10f;
    tintB+=db * 0.10f;
    gradDirty=true;
  }
  buildPalette(tintR, tintG, tintB);
}
void computeTint(const uint16_t* bmp) {
  uint32_t wt[12]={0};
  uint32_t sr[12]={0};
  uint32_t sg[12]={0};
  uint32_t sb[12]={0};
  uint32_t total=0;
  for (int i=0; i < ART_SIZE * ART_SIZE; i++) {
    uint16_t p=bmp[i];
    int r=(p >> 11) << 3;
    int g=((p >> 5) & 63) << 2;
    int b=(p & 31) << 3;
    int mx=max(r, max(g, b));
    int d=mx - min(r, min(g, b));
    if (mx < 50 || d * 4 < mx) continue;
    int h;
    if (mx==r) h=60 * (g - b) / d;
    else if (mx==g) h=120 + 60 * (b - r) / d;
    else h=240 + 60 * (r - g) / d;
    int bin=((h + 375) % 360) / 30;
    wt[bin]+=d;
    sr[bin]+=r * d;
    sg[bin]+=g * d;
    sb[bin]+=b * d;
    total+=d;
  }
  if (total < ART_SIZE * ART_SIZE * 6) {
    setTint(90, 90, 90);
    return;
  }
  int best=0;
  uint32_t bestScore=0;
  for (int i=0; i < 12; i++) {
    uint32_t score=wt[(i + 11) % 12] / 2 + wt[i] + wt[(i + 1) % 12] / 2;
    if (score > bestScore) {
      bestScore=score;
      best=i;
    }
  }
  float r=0;
  float g=0;
  float b=0;
  float n=0;
  for (int k=11; k <= 13; k++) {
    int i=(best + k) % 12;
    r+=sr[i];
    g+=sg[i];
    b+=sb[i];
    n+=wt[i];
  }
  r/=n;
  g/=n;
  b/=n;
  float m=max(r, max(g, b));
  float boost=(m > 1.0f && m < 80.0f) ? 80.0f / m : 1.0f;
  setTint(r * boost, g * boost, b * boost);
}
void drawBackground() {
  static const uint8_t bayer[4][4]={{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
  float t=millis() / 1000.0f;
  const int rad[3]={76, 68, 60};
  const int peak[3]={245,225,210};
  int bx[3];
  int by[3];
  int r2[3];
  int inv[3];
  bx[0]=(int)(50 + 46 * sinf(t * 1.20f));
  by[0]=(int)(36 + 30 * cosf(t * 0.93f));
  bx[1]=(int)(80 + 46 * cosf(t * 0.81f + 1.3f));
  by[1]=(int)(112 + 34 * sinf(t * 1.32f));
  bx[2]=(int)(64 + 54 * sinf(t * 0.63f + 2.4f));
  by[2]=(int)(76 + 54 * cosf(t * 0.72f + 0.7f));
  for (int i=0; i < 3; i++) {
    r2[i]=rad[i] * rad[i];
    inv[i]=(64 << 16) / r2[i];
  }
  for (int y=0; y < SCR_H; y++) {
    uint16_t* row=FB + y * SCR_W;
    int dy2[3];
    for (int i=0; i < 3; i++) dy2[i]=(y - by[i]) * (y - by[i]);
    for (int x=0; x < SCR_W; x++) {
      int r=gradRow[y][0]*0.30f;
      int g=gradRow[y][1]*0.30f;
      int b=gradRow[y][2]*0.30f;
      for (int i=0; i < 3; i++) {
        int dx=x - bx[i];
        int d2=dx * dx + dy2[i];
        if (d2 >= r2[i]) continue;
        int a=(blobLut[(d2 * inv[i]) >> 16] * peak[i]) >> 8;
        r+=((blobCol[i][0] - r) * a) >> 8;
        g+=((blobCol[i][1] - g) * a) >> 8;
        b+=((blobCol[i][2] - b) * a) >> 8;
      }
      int d=bayer[y & 3][x & 3];
      row[x]=pack565(r + (d >> 1), g + (d >> 2), b + (d >> 1));
    }
  }
}

void useFont(const uint8_t* font, uint16_t color) {
  txt.begin(*fb);
  txt.setFontMode(1);
  txt.setFont(font);
  txt.setForegroundColor(color);
}

void drawText(int x, int y, const char* s, uint16_t color) {
  useFont(u8g2_font_helvR08_tr, color);
  txt.setCursor(x, y);
  txt.print(s);
}

int textWidth(const char* s) {
  useFont(u8g2_font_helvR08_tr, C_WHITE);
  return txt.getUTF8Width(s);
}

void drawStatusBar() {
  static char tbuf[8]="--:--";
  static int bars=0;
  static uint32_t last=0;
  uint32_t now=millis();
  if (last==0 || now - last > 800) {
    last=now;
    getTimeString(tbuf);
    bars=wifiBars();
  }
  uint16_t dim=0x8410;
  drawText(3, 9, tbuf, C_WHITE);
  uint16_t bt=(uiActive && ui.phone) ? C_BLUE : dim;
  fb->drawLine(85, 1, 85, 9, bt);
  fb->drawLine(85, 1, 88, 3, bt);
  fb->drawLine(88, 3, 82, 7, bt);
  fb->drawLine(85, 9, 88, 7, bt);
  fb->drawLine(88, 7, 82, 3, bt);
  for (int i=0; i < 4; i++) {
    int h=2 + 2 * i;
    fb->fillRect(94 + 3 * i, 9 - h, 2, h, i < bars ? C_WHITE : dim);
  }
  int vol=uiActive ? constrain(ui.volume, 0, 100) : 0;
  fb->drawRect(108, 1, 16, 8, C_ICON);
  fb->fillRect(124, 3, 2, 4, C_ICON);
  fb->fillRect(110, 3, (12 * vol) / 100, 4, C_WHITE);
}

void drawNote(int cx, int cy, uint16_t c) {
  fb->fillRect(cx + 1, cy - 9, 2, 16, c);
  fb->fillCircle(cx - 2, cy + 7, 4, c);
  fb->fillRect(cx + 1, cy - 9, 7, 3, c);
}

void thick(int x0, int y0, int x1, int y1, uint16_t c) {
  fb->drawLine(x0, y0, x1, y1, c);
  if (abs(x1 - x0) >= abs(y1 - y0)) fb->drawLine(x0, y0 + 1, x1, y1 + 1, c);
  else fb->drawLine(x0 + 1, y0, x1 + 1, y1, c);
}

void drawShuffle(int cx, int cy, uint16_t c) {
  thick(cx - 6, cy - 4, cx - 3, cy - 4, c);
  thick(cx - 3, cy - 4, cx + 2, cy + 3, c);
  thick(cx + 2, cy + 3, cx + 3, cy + 3, c);
  thick(cx - 6, cy + 3, cx - 3, cy + 3, c);
  thick(cx - 3, cy + 3, cx + 2, cy - 4, c);
  thick(cx + 2, cy - 4, cx + 3, cy - 4, c);
  fb->fillTriangle(cx + 7, cy - 3, cx + 3, cy - 6, cx + 3, cy, c);
  fb->fillTriangle(cx + 7, cy + 3, cx + 3, cy, cx + 3, cy + 6, c);
}

void drawPrev(int cx, int cy, uint16_t c) {
  fb->fillRect(cx - 5, cy - 5, 2, 11, c);
  fb->fillTriangle(cx + 5, cy - 5, cx + 5, cy + 5, cx - 3, cy, c);
}

void drawNext(int cx, int cy, uint16_t c) {
  fb->fillTriangle(cx - 5, cy - 5, cx - 5, cy + 5, cx + 3, cy, c);
  fb->fillRect(cx + 4, cy - 5, 2, 11, c);
}

void drawRepeat(int cx, int cy, uint16_t c, uint8_t mode) {
  thick(cx - 7, cy + 3, cx - 7, cy - 1, c);
  thick(cx - 7, cy - 1, cx - 4, cy - 4, c);
  thick(cx - 4, cy - 4, cx + 2, cy - 4, c);
  fb->fillTriangle(cx + 2, cy - 7, cx + 2, cy - 1, cx + 6, cy - 4, c);
  thick(cx + 6, cy - 4, cx + 7, cy - 3, c);
  thick(cx + 7, cy - 3, cx + 7, cy + 1, c);
  thick(cx + 7, cy + 1, cx + 4, cy + 4, c);
  thick(cx + 4, cy + 4, cx - 2, cy + 4, c);
  fb->fillTriangle(cx - 2, cy + 1, cx - 2, cy + 7, cx - 6, cy + 4, c);
  thick(cx - 6, cy + 4, cx - 7, cy + 3, c);
  if (mode==2) {
    fb->setTextSize(1);
    fb->setTextColor(c);
    fb->setCursor(cx - 2, cy - 3);
    fb->print("1");
  }
}

uint32_t currentProgress() {
  uint32_t el=ui.progressMs;
  if (ui.playing) el+=millis() - ui.fetchedAt;
  return el > ui.durationMs ? ui.durationMs : el;
}

int marqueeOffset(const Marquee& m) {
  if (!m.scroll) return 0;
  const uint32_t pause=1600;
  uint32_t travel=(uint32_t)(m.w + 28) * 1000UL / 30UL;
  uint32_t t=(millis() - m.epoch) % (pause + travel);
  if (t < pause) return 0;
  return (int)((t - pause) * 30UL / 1000UL);
}

void setLine(Marquee& m, const String& t, const uint8_t* font) {
  m.text=t;
  useFont(font, C_WHITE);
  m.w=txt.getUTF8Width(t.c_str());
  m.scroll=m.w > TEXT_W;
  m.epoch=millis();
  m.dirty=true;
}

void drawLineText(Marquee& m, GFXcanvas16& cv, const uint8_t* font, int base, int top, uint16_t color) {
  int off=marqueeOffset(m);
  if (m.dirty || off != m.drawnOff) {
    cv.fillScreen(0);
    txt.begin(cv);
    txt.setFontMode(1);
    txt.setFont(font);
    txt.setForegroundColor(0xFFFF);
    int x=m.scroll ? -off : (TEXT_W - m.w) / 2;
    txt.setCursor(x, base);
    txt.print(m.text);
    if (m.scroll) {
      txt.setCursor(x + m.w + 28, base);
      txt.print(m.text);
    }
    m.drawnOff=off;
    m.dirty=false;
  }
  const uint16_t* src=cv.getBuffer();
  for (int pass=0; pass < 2; pass++) {
    for (int y=0; y < cv.height(); y++) {
      const uint16_t* row=src + y * TEXT_W;
      for (int x=0; x < TEXT_W; x++) {
        if (!row[x]) continue;
        int a=255;
        if (m.scroll) {
          int e=x < TEXT_W - 1 - x ? x : TEXT_W - 1 - x;
          if (e < 8) a=e * 32 + 31;
        }
        if (pass==0) blendPx(5 + x, top + y + 1, C_BLACK, a * 130 / 255);
        else blendPx(4 + x, top + y, color, a);
      }
    }
  }
}

void drawArt() {
  shadowRR(ART_X + 5, ART_Y + 5, ART_SIZE, ART_SIZE, ART_RAD + 2, 45);
  shadowRR(ART_X + 3, ART_Y + 3, ART_SIZE, ART_SIZE, ART_RAD, 110);
  if (!artHas[artCur]) {
    glass(ART_X, ART_Y, ART_SIZE, ART_SIZE, ART_RAD, 46, 60, 170);
    drawNote(ART_X + 32, ART_Y + 32, C_ICON);
    return;
  }
  uint32_t age=millis() - artFadeStart;
  int fade=age >= 420 ? 255 : (int)(age * 255 / 420);
  bool mix=fade < 255 && artHas[artPrev];
  for (int y=0; y < ART_SIZE; y++) {
    int ins=insetTab[y];
    uint16_t* dst=FB + (ART_Y + y) * SCR_W + ART_X;
    const uint16_t* s=artBmp[artCur] + y * ART_SIZE;
    if (mix) {
      const uint16_t* q=artBmp[artPrev] + y * ART_SIZE;
      for (int x=ins; x < ART_SIZE - ins; x++) dst[x]=blend565(s[x], q[x], (uint8_t)fade);
    } else {
      for (int x=ins; x < ART_SIZE - ins; x++) dst[x]=s[x];
    }
  }
}

void drawProgress(uint32_t el, uint32_t dur) {
  float f=dur > 0 ? (float)el / (float)dur : 0.0f;
  if (f > 1.0f) f=1.0f;
  float px=f * 120.0f;
  int full=(int)px;
  uint8_t fracA=(uint8_t)((px - full) * 255.0f);
  for (int dy=-1; dy <= 1; dy++) {
    int y=BAR_Y + dy;
    int inset=dy==0 ? 0 : 1;
    for (int x=4 + inset; x < 124 - inset; x++) blendPx(x, y, C_WHITE, 64);
    for (int x=4 + inset; x < 4 + full; x++) blendPx(x, y, C_WHITE, 255);
    if (full < 120) blendPx(4 + full, y, C_WHITE, fracA);
  }
  int kx=4 + (int)(px + 0.5f);
  blendDisc(kx, BAR_Y, 5, C_WHITE, 50);
  fb->fillCircle(kx, BAR_Y, 3, C_WHITE);
  char a[8];
  char b[8];
  fmtTime(el, a);
  fmtTime(dur, b);
  drawText(4, TIME_Y + 8, a, C_ICON);
  drawText(124 - textWidth(b), TIME_Y + 8, b, C_ICON);
}

void drawFx() {
  if (fxIdx < 0) return;
  uint32_t age=millis() - fxStart;
  if (age >= 380) {
    fxIdx=-1;
    return;
  }
  int rad=7 + (int)(age / 60);
  if (rad > 12) rad=12;
  blendDisc(btnX[fxIdx], CTRL_Y, rad, C_WHITE, 150 - (int)(age * 150 / 380));
}

void drawDock() {
  glass(3, DOCK_Y, 122, DOCK_H, 10, 34, 40, 160);
  uint16_t sc=ui.shuffle ? C_GREEN : C_ICON;
  uint16_t rc=ui.repeatMode > 0 ? C_GREEN : C_ICON;
  if (ui.shuffle) blendDisc(btnX[0], CTRL_Y, 9, C_GREEN, 45);
  if (ui.repeatMode > 0) blendDisc(btnX[4], CTRL_Y, 9, C_GREEN, 45);
  drawFx();
  drawShuffle(btnX[0], CTRL_Y, sc);
  drawPrev(btnX[1], CTRL_Y, C_WHITE);
  if (ui.playing) {
    fb->fillRect(60, CTRL_Y - 5, 3, 10, C_WHITE);
    fb->fillRect(65, CTRL_Y - 5, 3, 10, C_WHITE);
  } else {
    fb->fillTriangle(61, CTRL_Y - 5, 61, CTRL_Y + 5, 69, CTRL_Y, C_WHITE);
  }
  drawNext(btnX[3], CTRL_Y, C_WHITE);
  drawRepeat(btnX[4], CTRL_Y, rc, ui.repeatMode);
  if (ui.shuffle) fb->fillRect(btnX[0] - 1, CTRL_Y + 8, 2, 2, sc);
  if (ui.repeatMode > 0) fb->fillRect(btnX[4] - 1, CTRL_Y + 8, 2, 2, rc);
}

void drawActive() {
  drawArt();
  drawLineText(titleLine, *titleCanvas, u8g2_font_helvB12_tr, 13, TITLE_Y, C_WHITE);
  drawLineText(artistLine, *artistCanvas, u8g2_font_helvR08_tr, 8, ARTIST_Y, C_ICON);
  drawProgress(currentProgress(), ui.durationMs);
  drawDock();
}

void drawIdleScreen() {
  glass(14, 34, 100, 92, 14, 36, 50, 170);
  fb->fillCircle(64, 66, 17, C_GREEN);
  drawNote(64, 66, C_BLACK);
  drawText((SCR_W - textWidth(ui.note1.c_str())) / 2, 103, ui.note1.c_str(), C_WHITE);
  drawText((SCR_W - textWidth(ui.note2.c_str())) / 2, 117, ui.note2.c_str(), C_ICON);
}

void renderFrame() {
  stepTint();
  drawBackground();
  if (uiActive) drawActive();
  else drawIdleScreen();
  drawStatusBar();
  tft.drawRGBBitmap(0, 0, FB, SCR_W, SCR_H);
}

void applyState(const PlayerState& ns) {
  if (!ns.active) {
    if (uiActive) setTint(30, 150, 70);
    ui=ns;
    uiActive=false;
    return;
  }
  if (!uiActive || ns.artist != ui.artist) setLine(artistLine, ns.artist, u8g2_font_helvR08_tr);
  if (!uiActive || ns.title != ui.title || ns.trackId != ui.trackId) setLine(titleLine, ns.title, u8g2_font_helvB12_tr);
  ui=ns;
  uiActive=true;
}

int jpgSrcW=ART_SIZE;
int jpgSrcH=ART_SIZE;

uint16_t enhance(uint16_t p) {
  int r=((p >> 11) & 31) * 255 / 31;
  int g=((p >> 5) & 63) * 255 / 63;
  int b=(p & 31) * 255 / 31;
  int l=(r * 77 + g * 150 + b * 29) >> 8;
  r=l + (r - l) * 118 / 100;
  g=l + (g - l) * 118 / 100;
  b=l + (b - l) * 118 / 100;
  r=(r - 128) * 108 / 100 + 128;
  g=(g - 128) * 108 / 100 + 128;
  b=(b - 128) * 108 / 100 + 128;
  return pack565(r, g, b);
}

bool drawJpegBlock(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t* bitmap) {
  if (!decodeTarget) return false;
  for (int j=0; j < h; j++) {
    int sy=y + j;
    if (sy < 0 || sy >= jpgSrcH) continue;
    for (int i=0; i < w; i++) {
      int sx=x + i;
      if (sx < 0 || sx >= jpgSrcW) continue;
      uint16_t p=bitmap[j * w + i];
      if (ART_BYTE_SWAP) p=(p >> 8) | (p << 8);
      p=enhance(p);
      for (int yy=sy * ART_SIZE / jpgSrcH; yy < (sy + 1) * ART_SIZE / jpgSrcH; yy++) {
        for (int xx=sx * ART_SIZE / jpgSrcW; xx < (sx + 1) * ART_SIZE / jpgSrcW; xx++) {
          decodeTarget[yy * ART_SIZE + xx]=p;
        }
      }
    }
  }
  return true;
}

void handleArt() {
  if (!artNew || !uiActive) return;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  uint8_t* buf=artBuf;
  size_t len=artLen;
  artBuf=nullptr;
  artLen=0;
  artNew=false;
  xSemaphoreGive(stateMutex);
  int target=1 - artCur;
  bool ok=false;
  if (buf) {
    decodeTarget=artBmp[target];
    memset(decodeTarget, 0, ART_SIZE * ART_SIZE * sizeof(uint16_t));
    uint16_t jw=0;
    uint16_t jh=0;
    int res=TJpgDec.getJpgSize(&jw, &jh, buf, len);
    if (res==0 && jw > 0 && jh > 0) {
      int scale=1;
      while (scale < 8 && jw / (scale * 2) >= ART_SIZE) scale*=2;
      TJpgDec.setJpgScale(scale);
      jpgSrcW=jw / scale;
      jpgSrcH=jh / scale;
      res=TJpgDec.drawJpg(0, 0, buf, len);
    }
    Serial.printf("Art decode: %d\n", res);
    ok=res==0;
    decodeTarget=nullptr;
    free(buf);
  }
  artHas[target]=ok;
  artPrev=artCur;
  artCur=target;
  artFadeStart=millis();
  if (ok) computeTint(artBmp[target]);
  else setTint(70, 70, 80);
}

void sendCommand(int cmd) {
  xQueueSend(cmdQueue, &cmd, 0);
}

void dispatch(int cmd) {
  if (uiActive) {
    if (cmd==CMD_PLAYPAUSE) {
      ui.progressMs=currentProgress();
      ui.fetchedAt=millis();
      ui.playing=!ui.playing;
    } else if (cmd==CMD_SHUFFLE) {
      ui.shuffle=!ui.shuffle;
    } else if (cmd==CMD_REPEAT) {
      ui.repeatMode=(ui.repeatMode + 1) % 3;
    }
  }
  int idx=-1;
  if (cmd==CMD_SHUFFLE) idx=0;
  else if (cmd==CMD_PREV) idx=1;
  else if (cmd==CMD_PLAYPAUSE) idx=2;
  else if (cmd==CMD_NEXT) idx=3;
  else if (cmd==CMD_REPEAT) idx=4;
  fxIdx=idx;
  fxStart=millis();
  sendCommand(cmd);
}

void handleButton() {
  static bool lastRaw=HIGH;
  static bool stable=HIGH;
  static uint32_t lastChange=0;
  static uint32_t pressedAt=0;
  static uint32_t lastClickAt=0;
  static uint8_t clicks=0;
  bool raw=digitalRead(BUTTON_PIN);
  uint32_t now=millis();
  if (raw != lastRaw) {
    lastRaw=raw;
    lastChange=now;
  }
  if (now - lastChange > 30 && raw != stable) {
    stable=raw;
    if (stable==LOW) {
      pressedAt=now;
    } else {
      uint32_t held=now - pressedAt;
      if (held >= 2000) {
        dispatch(CMD_REPEAT);
      } else if (held >= 800) {
        dispatch(CMD_SHUFFLE);
      } else {
        clicks++;
        lastClickAt=now;
      }
    }
  }
  if (clicks > 0 && stable==HIGH && now - lastClickAt > 350) {
    dispatch(clicks==1 ? CMD_PLAYPAUSE : (clicks==2 ? CMD_NEXT : CMD_PREV));
    clicks=0;
  }
}

void bootLine(int y, const char* s, uint16_t color) {
  bootTxt.setForegroundColor(color);
  bootTxt.setCursor(4, y);
  bootTxt.print(s);
}

void showText(const char* a, const char* b, const char* c) {
  tft.fillScreen(C_BLACK);
  bootLine(48, a, C_WHITE);
  bootLine(66, b, C_LIGHT);
  bootLine(84, c, C_LIGHT);
}

void connectWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  while (WiFi.status() != WL_CONNECTED) {
    showText("Connecting to WiFi", WIFI_SSID, "");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    uint32_t start=millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) delay(250);
  }
}

void runSetupServer() {
  WebServer server(80);
  String authUrl="https://accounts.spotify.com/authorize?client_id=" + String(SPOTIFY_CLIENT_ID) +
                 "&amp;response_type=code&amp;scope=user-read-playback-state%20user-modify-playback-state&amp;redirect_uri=" +
                 urlEncode(String(SPOTIFY_REDIRECT_URI));
  String page="<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'></head>"
              "<body style='font-family:sans-serif;padding:16px'><h2>Spotify setup</h2>"
              "<p>1. <a target='_blank' href='" + authUrl + "'>Log in to Spotify and tap Agree</a></p>"
              "<p>2. The next page will fail to load. That is expected. Copy the full address from the browser address bar.</p>"
              "<p>3. Come back to this page and paste it here:</p>"
              "<form method='POST' action='/auth'><textarea name='u' rows='6' style='width:100%'></textarea><br><br>"
              "<button type='submit' style='padding:10px 20px'>Save</button></form></body></html>";
  server.on("/", HTTP_GET, [&]() {
    server.send(200, "text/html", page);
  });
  server.on("/auth", HTTP_POST, [&]() {
    String u=server.arg("u");
    int i=u.indexOf("code=");
    if (i < 0) {
      server.send(400, "text/plain", "No code found in the pasted text. Go back and try again.");
      return;
    }
    String code=u.substring(i + 5);
    int j=code.indexOf('&');
    if (j >= 0) code=code.substring(0, j);
    code.trim();
    String body="grant_type=authorization_code&code=" + code + "&redirect_uri=" + urlEncode(String(SPOTIFY_REDIRECT_URI));
    String a;
    String r;
    int e=0;
    if (tokenRequest(body, a, r, e) && r.length() > 0) {
      prefs.putString("rt", r);
      server.send(200, "text/plain", "Saved. The display is restarting.");
      delay(1500);
      ESP.restart();
    } else {
      server.send(400, "text/plain", "Spotify rejected the code. Check client ID, secret and redirect URI, then repeat from step 1. Codes work only once.");
    }
  });
  server.begin();
  showText("Spotify setup needed", "On your phone open:", "http://");
  bootLine(102, WiFi.localIP().toString().c_str(), C_GREEN);
  for (;;) {
    server.handleClient();
    delay(2);
  }
}

void setup() {
  pinMode(4, OUTPUT);
  digitalWrite(4, HIGH);
  Serial.begin(115200);
  delay(200);
  Serial.printf("Boot reason %d, free heap %u\n", (int)esp_reset_reason(), (unsigned)ESP.getFreeHeap());
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  tft.initR(TFT_TAB);
  tft.setSPISpeed(TFT_SPI_HZ);
  if (TFT_INVERT) tft.invertDisplay(true);
  tft.setRotation(2);
  tft.setTextWrap(false);
  tft.fillScreen(C_BLACK);
  fb=new GFXcanvas16(SCR_W, SCR_H);
  titleCanvas=new GFXcanvas16(TEXT_W, TITLE_H);
  artistCanvas=new GFXcanvas16(TEXT_W, ARTIST_H);
  for (int i=0; i < 2; i++) artBmp[i]=(uint16_t*)calloc(ART_SIZE * ART_SIZE, sizeof(uint16_t));
  if (!fb->getBuffer() || !titleCanvas->getBuffer() || !artistCanvas->getBuffer() || !artBmp[0] || !artBmp[1]) {
    Serial.println("Display buffer allocation failed");
    tft.fillScreen(ST77XX_RED);
    for (;;) delay(1000);
  }
  FB=fb->getBuffer();
  fb->setTextWrap(false);
  bootTxt.begin(tft);
  bootTxt.setFontMode(1);
  bootTxt.setFont(u8g2_font_helvR08_tr);
  initTables();
  TJpgDec.setCallback(drawJpegBlock);
  TJpgDec.setSwapBytes(false);
  TJpgDec.setJpgScale(1);
  prefs.begin("spotify", false);
  refreshToken=prefs.getString("rt", "");
  connectWifi();
  configTime(UTC_OFFSET_SECONDS, 0, "pool.ntp.org", "time.google.com");
  if (refreshToken.length()==0) runSetupServer();
  stateMutex=xSemaphoreCreateMutex();
  cmdQueue=xQueueCreate(6, sizeof(int));
  setNote(sharedState, "Connecting to Spotify", "Please wait");
  applyState(sharedState);
  xTaskCreatePinnedToCore(netTask, "net", 16384, nullptr, 1, nullptr, 0);
}

void loop() {
  handleButton();
  uint32_t v=stateVersion;
  if (v != seenVersion) {
    PlayerState copy;
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    copy=sharedState;
    xSemaphoreGive(stateMutex);
    seenVersion=v;
    applyState(copy);
  }
  handleArt();
  uint32_t now=millis();
  if (now - lastFrame >= FRAME_MS) {
    lastFrame=now;
    renderFrame();
  }
  delay(1);
}