// Host mock of the parts of WLED 16 (and Arduino) that the SD GIF usermod uses.
#pragma once
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <strings.h>
#include <algorithm>
#include <string>
#include <map>
#include <functional>
#include <memory>
#include <vector>
#include <set>
using std::min; using std::max;
typedef uint8_t byte;

// ---------------- Arduino-ish
#define PROGMEM
#define PSTR(s) (s)
struct __FlashStringHelper;
#define F(s)     (reinterpret_cast<const __FlashStringHelper *>(s))
#define FPSTR(p) (reinterpret_cast<const __FlashStringHelper *>(p))
inline uint8_t pgm_read_byte(const void *p) { return *static_cast<const uint8_t *>(p); }
#define constrain(amt,low,high) ((amt)<(low)?(low):((amt)>(high)?(high):(amt)))
#define INPUT_PULLUP 5
extern uint32_t g_now;
inline uint32_t millis() { return g_now; }
inline void pinMode(int, int) {}
#define DEBUG_PRINTF_P(...) do { if (getenv("VERBOSE")) printf(__VA_ARGS__); } while (0)

struct String {
  std::string s;
  String() {}
  String(const char *c) : s(c ? c : "") {}
  String(const __FlashStringHelper *c) : s(reinterpret_cast<const char *>(c)) {}
  explicit String(unsigned v) : s(std::to_string(v)) {}
  explicit String(unsigned long v) : s(std::to_string(v)) {}
  explicit String(int v) : s(std::to_string(v)) {}
  String &operator=(const __FlashStringHelper *c) { s = reinterpret_cast<const char *>(c); return *this; }
  String &operator+=(const char *c) { s += c; return *this; }
  String &operator+=(const __FlashStringHelper *c) { s += reinterpret_cast<const char *>(c); return *this; }
  String &operator+=(char c) { s += c; return *this; }
  String &operator+=(const String &o) { s += o.s; return *this; }
  String &operator+=(unsigned v) { s += std::to_string(v); return *this; }
  String &operator+=(unsigned long v) { s += std::to_string(v); return *this; }
  String &operator+=(int v) { s += std::to_string(v); return *this; }
  const char *c_str() const { return s.c_str(); }
};
struct Print {
  std::string out;
  void print(const char *c) { out += c; }
  void print(const __FlashStringHelper *c) { out += reinterpret_cast<const char *>(c); }
};

// ---------------- colors / memory
#define RGBW32(r,g,b,w) (uint32_t((byte(w) << 24) | (byte(r) << 16) | (byte(g) << 8) | (byte(b))))
#define BLACK (uint32_t)0x000000
#define MALLOC_CAP_DMA 1
#define MALLOC_CAP_INTERNAL 2
#define MALLOC_CAP_8BIT 4
extern size_t g_allocs;
inline void *p_malloc(size_t n) { g_allocs++; return malloc(n); }
inline void  p_free(void *p)    { g_allocs--; free(p); }
inline void *d_malloc(size_t n) { g_allocs++; return malloc(n); }
inline void  d_free(void *p)    { g_allocs--; free(p); }
inline void *heap_caps_malloc(size_t n, int) { g_allocs++; return malloc(n); }
inline void  heap_caps_free(void *p) { g_allocs--; free(p); }
inline uint32_t hw_random(uint32_t lim) { return lim ? uint32_t(rand()) % lim : 0; }

// ---------------- pins
typedef struct PinManagerPinType { int8_t pin; bool isOutput; } managed_pin_type;
enum struct PinOwner : uint8_t { None = 0, HUB75 = 0x8E, UM_SdCard = 0x25 };
namespace PinManager {
  extern std::map<int, PinOwner> owners;
  inline bool isPinOk(uint8_t g, bool = true) { return g < 49 && !(g > 21 && g < 33); }
  inline bool isPinAllocated(uint8_t g, PinOwner tag = PinOwner::None) {
    auto it = owners.find(g); if (it == owners.end()) return false;
    return tag == PinOwner::None || it->second == tag;
  }
  inline const char *getPinOwnerName(uint8_t g) { return owners.count(g) && owners[g] == PinOwner::HUB75 ? "HUB75" : "Usermod"; }
  inline bool allocateMultiplePins(const managed_pin_type *a, uint8_t n, PinOwner tag) {
    for (int i = 0; i < n; i++) if (a[i].pin >= 0 && owners.count(a[i].pin)) return false;
    for (int i = 0; i < n; i++) if (a[i].pin >= 0) owners[a[i].pin] = tag;
    return true;
  }
  inline bool deallocateMultiplePins(const managed_pin_type *a, uint8_t n, PinOwner tag) {
    for (int i = 0; i < n; i++) if (a[i].pin >= 0 && owners.count(a[i].pin) && owners[a[i].pin] == tag) owners.erase(a[i].pin);
    return true;
  }
}

// ---------------- segments / strip
struct Segment {
  uint8_t speed = 128, intensity = 1, custom1 = 10, custom2 = 60;
  struct { uint8_t custom3 : 5; bool check1 : 1; bool check2 : 1; bool check3 : 1; };
  int w = 128, h = 32;
  mutable std::vector<uint32_t> px;
  static unsigned _vW, _vH;
  Segment() : custom3(12), check1(true), check2(false), check3(false) { px.assign(w * h, 0); }
  static unsigned vWidth() { return _vW; }
  static unsigned vHeight() { return _vH; }
  bool is2D() const { return w > 1 && h > 1; }
  void setPixelColorXY(int x, int y, uint32_t c) const { if ((unsigned)x < _vW && (unsigned)y < _vH) px[y * w + x] = c; }
  void fill(uint32_t c) const { std::fill(px.begin(), px.end(), c); }
  void resize(int W, int H) { w = W; h = H; px.assign(w * h, 0); }
};
extern uint32_t g_colors[3];
struct Strip {
  Segment *_currentSegment = nullptr;
  std::vector<Segment> segs = std::vector<Segment>(2);
  uint8_t idx = 0;
  void (*fx)() = nullptr; const char *fxData = nullptr;
  uint8_t getCurrSegmentId() const { return idx; }
  Segment &getSegment(unsigned i) { return segs[i]; }
  uint8_t addEffect(uint8_t, void (*f)(), const char *d) { fx = f; fxData = d; return 200; }
};
extern Strip strip;
#define SEGMENT     (*strip._currentSegment)
#define SEG_W       Segment::vWidth()
#define SEG_H       Segment::vHeight()
#define SEGCOLOR(x) g_colors[x]

// ---------------- tiny JSON DOM (just what the usermod touches)
struct JNode {
  enum T { Null, Bool, Num, Str, Obj, Arr } t = Null;
  bool b = false; double n = 0; std::string s;
  std::map<std::string, std::shared_ptr<JNode>> o; std::vector<std::shared_ptr<JNode>> a;
};
using JP = std::shared_ptr<JNode>;
inline std::string jkey(const char *k) { return k; }
inline std::string jkey(const __FlashStringHelper *k) { return reinterpret_cast<const char *>(k); }
struct JsonObject;
struct JsonVariant {
  JP parent; std::string key; JP node;
  JsonVariant() {}
  JsonVariant(JP p, std::string k) : parent(p), key(k) { if (p && p->o.count(k)) node = p->o[k]; }
  bool isNull() const { return !node || node->t == JNode::Null; }
  JP make() { if (!node) { node = std::make_shared<JNode>(); if (parent) parent->o[key] = node; } return node; }
  JsonVariant &operator=(bool v)            { auto n = make(); n->t = JNode::Bool; n->b = v; return *this; }
  JsonVariant &operator=(int v)             { auto n = make(); n->t = JNode::Num; n->n = v; return *this; }
  JsonVariant &operator=(int8_t v)          { return *this = int(v); }
  JsonVariant &operator=(uint16_t v)        { return *this = int(v); }
  JsonVariant &operator=(char *v)           { auto n = make(); n->t = JNode::Str; n->s = v; return *this; }
  JsonVariant &operator=(const char *v)     { auto n = make(); n->t = JNode::Str; n->s = v; return *this; }
  bool operator|(bool d) const { return isNull() ? d : (node->t == JNode::Bool ? node->b : node->n != 0); }
  template <typename T> T as() const;
};
template <> inline bool   JsonVariant::as<bool>()   const { return node && (node->t == JNode::Bool ? node->b : node->n != 0); }
template <> inline int    JsonVariant::as<int>()    const { return node ? (node->t == JNode::Str ? atoi(node->s.c_str()) : int(node->n)) : 0; }
template <> inline String JsonVariant::as<String>() const { return node && node->t == JNode::Str ? String(node->s.c_str()) : String(); }
struct JsonArray {
  JP node;
  void add(const String &v)               { auto n = std::make_shared<JNode>(); n->t = JNode::Str; n->s = v.s; node->a.push_back(n); }
  void add(const __FlashStringHelper *v)  { add(String(v)); }
  void add(float v)                       { auto n = std::make_shared<JNode>(); n->t = JNode::Num; n->n = v; node->a.push_back(n); }
  void add(uint32_t v)                    { add(float(v)); }
};
struct JsonObject {
  JP node;
  JsonObject() {}
  JsonObject(JP n) : node(n) {}
  JsonObject(const JsonVariant &v) : node(v.node && v.node->t == JNode::Obj ? v.node : nullptr) {}
  bool isNull() const { return !node; }
  template <typename K> JsonVariant operator[](K k) { return JsonVariant(node, jkey(k)); }
  template <typename K> JsonObject createNestedObject(K k) { auto n = std::make_shared<JNode>(); n->t = JNode::Obj; node->o[jkey(k)] = n; return JsonObject(n); }
  template <typename K> JsonArray  createNestedArray(K k)  { auto n = std::make_shared<JNode>(); n->t = JNode::Arr; node->o[jkey(k)] = n; return JsonArray{n}; }
};
inline JsonObject newObject() { auto n = std::make_shared<JNode>(); n->t = JNode::Obj; return JsonObject(n); }
inline std::string dump(const JP &n) {
  if (!n) return "null";
  switch (n->t) {
    case JNode::Null: return "null";
    case JNode::Bool: return n->b ? "true" : "false";
    case JNode::Num: { char b[32]; snprintf(b, sizeof(b), "%g", n->n); return b; }
    case JNode::Str: return "\"" + n->s + "\"";
    case JNode::Arr: { std::string r = "["; for (size_t i = 0; i < n->a.size(); i++) r += (i ? "," : "") + dump(n->a[i]); return r + "]"; }
    case JNode::Obj: { std::string r = "{"; bool f = true; for (auto &kv : n->o) { r += (f ? "" : ",") + ("\"" + kv.first + "\":") + dump(kv.second); f = false; } return r + "}"; }
  }
  return "";
}

// WLED's helper (fcn_declare.h)
template <typename DestType> bool getJsonValue(const JsonVariant &element, DestType &destination) {
  if (element.isNull()) return false;
  destination = element.as<DestType>();
  return true;
}
template <typename DestType, typename DefaultType> bool getJsonValue(const JsonVariant &element, DestType &destination, const DefaultType defaultValue) {
  if (!getJsonValue(element, destination)) { destination = defaultValue; return false; }
  return true;
}

// ---------------- usermods
// ---------------- web server (ESPAsyncWebServer as WLED 16 ships it): just enough for a chunked download
#define HTTP_GET 1
#define RESPONSE_TRY_AGAIN 0xFFFFFFFF
typedef std::function<size_t(uint8_t *, size_t, size_t)> AwsResponseFiller;
struct AsyncWebServerResponse {
  int code = 200; std::string type, body; AwsResponseFiller filler; std::map<std::string, std::string> headers;
  void addHeader(const String &k, const String &v) { headers[k.s] = v.s; }
};
struct AsyncWebServerRequest {
  AsyncWebServerResponse *sent = nullptr;
  AsyncWebServerResponse *beginChunkedResponse(const String &type, AwsResponseFiller f) { auto *r = new AsyncWebServerResponse(); r->type = type.s; r->filler = f; return r; }
  void send(AsyncWebServerResponse *r) { delete sent; sent = r; }
  void send(int code, const String &type, const String &body) { auto *r = new AsyncWebServerResponse(); r->code = code; r->type = type.s; r->body = body.s; send(r); }
  ~AsyncWebServerRequest() { delete sent; }
};
typedef std::function<void(AsyncWebServerRequest *)> ArRequestHandlerFunction;
struct AsyncWebServer {
  std::map<std::string, ArRequestHandlerFunction> get;
  void on(const char *uri, int method, ArRequestHandlerFunction f) { if (method == HTTP_GET) get[uri] = f; }
};
extern AsyncWebServer server;
extern bool correctPIN;

#define USERMOD_ID_UNSPECIFIED 1
class Usermod {
public:
  virtual ~Usermod() {}
  virtual void setup() = 0;
  virtual void loop() = 0;
  virtual void appendConfigData(Print &) {}
  virtual void addToJsonInfo(JsonObject &) {}
  virtual void readFromJsonState(JsonObject &) {}
  virtual void addToConfig(JsonObject &) {}
  virtual bool readFromConfig(JsonObject &) { return true; }
  virtual void onUpdateBegin(bool) {}
  virtual uint16_t getId() { return USERMOD_ID_UNSPECIFIED; }
};
extern Usermod *g_usermod;
#define REGISTER_USERMOD(x) Usermod *g_usermod = &x
