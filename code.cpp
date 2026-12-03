// 손가락 피아노 제어 프로그램 (C 스타일로 작성)
//
// 손 인식 모델(~/model/piano.py)이 hand.txt에 손가락 좌표를 계속 기록한다.
// 이 프로그램은 그 좌표로 손가락이 눌렸는지 판별해서 건반 소리를 정한다.
//
// hand.txt 형식
//   seq 1598687                 <- 프레임마다 증가하는 번호
//   hands 1                     <- 감지된 손 개수 (0~2)
//   Left x,y,z x,y,z ... (21개)  <- 손 하나당 한 줄, MediaPipe 랜드마크 순서
// x, y는 화면 비율(0~1)이고 y는 아래로 갈수록 커진다.

#include <gpiod.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "web_server.hpp"

/* ===================== 설정 ===================== */

#define HAND_PATH "/home/ubuntu/model/run/hand.txt"
#define WEB_PORT 8080
#define GPIO_CHIP "/dev/gpiochip0"

enum { LEFT = 0, RIGHT = 1, SIDES = 2 };
enum { FINGERS = 5, POINTS = 21 };

static const char* const kSideName[SIDES] = {"Left", "Right"};

/* 핀 번호 (BCM) */
static const unsigned kTrigPin[SIDES] = {5, 16};
static const unsigned kEchoPin[SIDES] = {6, 20};
static const unsigned kLedPin[SIDES] = {13, 21};
static const unsigned kBuzzerPin[SIDES] = {17, 18};
static const unsigned kButtonPin = 23;

/* 거리 단계 (cm, 임시값). 가까울수록 단계가 높고 옥타브가 올라간다.
 *   30cm 이상 -> 0단계, 20~30 -> 1, 10~20 -> 2, 10cm 미만 -> 3 */
enum { LEVELS = 4 };
static const float kLevelEdge[LEVELS - 1] = {30.0f, 20.0f, 10.0f};
static const float kLevelHysteresis = 1.5f;  /* 경계에서 단계가 떨리지 않게 */
static const float kMaxDistance = 60.0f;     /* 이보다 멀면 손이 없는 것 */

/* LED 밝기: kLedNear 이내면 최대, kLedFar 이상이면 꺼짐 */
static const float kLedNear = 5.0f;
static const float kLedFar = 50.0f;

static const int kStartPower = 0;  /* 처음에는 꺼진 상태, 버튼으로 켠다 */

/* 손가락 순서: 0 엄지, 1 검지, 2 중지, 3 약지, 4 소지 */
static const int kTip[FINGERS] = {4, 8, 12, 16, 20};  /* 손끝 */
static const int kBase[FINGERS] = {2, 5, 9, 13, 17};  /* 손가락 뿌리 관절 */

/* 눌림 판정
 *
 * 높이: 손끝이 자기 뿌리 관절보다 화면에서 얼마나 아래에 있는지를
 *       손가락 뿌리 폭(검지~소지 관절 거리)으로 나눈 값. 뿌리 폭은
 *       카메라가 정면에 있어도 짧아지지 않아서 값이 튀지 않는다.
 * 상대 높이: 내 높이 - 나머지 네 손가락 높이의 중간값.
 *       손 전체가 움직이면 다 같이 바뀌므로 0에 가깝게 남는다.
 * 점수: 상대 높이가 평소(기준)보다 얼마나 커졌는지.
 *
 * 한 손에는 한 손가락만 눌린다. 점수가 가장 큰 손가락이 kPressScore를
 * 넘으면 눌림, kReleaseScore 아래로 내려오면 뗌. 다른 손가락 점수가
 * 지금 손가락보다 kSwitchMargin 이상 크면 그 손가락으로 바뀐다. */
static const float kPressScore = 0.35f;
static const float kReleaseScore = 0.15f;
static const float kSwitchMargin = 0.20f;

/* 안 눌린 손가락의 기준을 현재 자세 쪽으로 따라가게 하는 비율 */
static const float kBaselineFollow = 0.10f;

/* 뿌리 폭이 평소보다 이 비율 넘게 바뀐 프레임은 인식 오류로 보고 건너뛴다 */
static const float kScaleGlitch = 0.40f;

/* 카메라 화면 가로/세로 비율 (640x480). x, y를 같은 단위로 맞출 때 쓴다 */
static const float kAspect = 640.0f / 480.0f;

/* 인식이 잠깐 끊겨도 이 시간 안에 다시 잡히면 같은 손으로 이어서 본다 */
static const long long kLostGraceNs = 600000000LL;   /* 0.6초 */
/* 손이 이 시간 넘게 안 보이면 누르고 있던 소리를 끈다 */
static const long long kLostReleaseNs = 150000000LL; /* 0.15초 */
/* 손이 새로 들어온 직후 이 시간 동안은 기준만 맞춘다 */
static const long long kSettleNs = 300000000LL;      /* 0.3초 */

/* 모델이 이 시간 넘게 새 프레임을 안 쓰면 손이 없는 것으로 본다 */
static const long long kHandStaleNs = 1000000000LL;

/* 건반: 손가락 5개가 도레미파솔. 실제 피아노처럼 왼손은 소지가 도,
 * 오른손은 엄지가 도. */
static const int kSemitone[FINGERS] = {0, 2, 4, 5, 7};
static const char* const kKeyName[FINGERS] = {"C", "D", "E", "F", "G"};
static const int kFingerKey[SIDES][FINGERS] = {
    {4, 3, 2, 1, 0},  /* 왼손: 엄지=솔 ... 소지=도 */
    {0, 1, 2, 3, 4},  /* 오른손: 엄지=도 ... 소지=솔 */
};
static const int kBaseOctave[SIDES] = {3, 4};  /* 가장 멀 때의 옥타브 */

/* ===================== 상태 ===================== */

typedef struct {
  float x, y, z;
} Point;

typedef struct {
  int present;                         /* 이번 프레임에 화면에 있는지 */
  int tracking;                        /* 잠깐 끊겨도 이어서 보는 중인지 */
  Point pt[POINTS];
  float scale;                         /* 손가락 뿌리 폭 (부드럽게 따라감) */
  float score[FINGERS];                /* 눌림 점수 */
  float baseline[FINGERS];             /* 평소 상대 높이 */
  int pressed[FINGERS];                /* 한 손에 최대 하나만 1 */
  unsigned long press_order[FINGERS];
  long long appeared_at;               /* 손이 새로 들어온 시각 */
  long long last_seen;                 /* 마지막으로 보인 시각 */
} Hand;

typedef struct {
  int power;          /* 버튼으로 켜고 끈다 */
  long seq;
  Hand hand[SIDES];
  float distance[SIDES];  /* cm, 측정 실패나 범위 밖이면 -1 */
  int level[SIDES];   /* 거리 단계, 가까울수록 큼 */
  int key[SIDES];     /* 지금 울리는 건반 0~4, 없으면 -1 */
  int octave[SIDES];
  int freq[SIDES];    /* Hz, 0이면 무음 */
  int led[SIDES];     /* 밝기 0~100 */
} PianoData;

/* 메인 루프, 초음파 스레드, 웹 스레드가 같이 쓰므로 g_lock으로 보호한다.
 * 부저와 LED 스레드는 freq/led만 __atomic으로 읽는다. */
static PianoData g_data;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t g_stop = 0;

/* ===================== 시간 ===================== */

static long long now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void sleep_ns(long long ns) {
  struct timespec ts;
  ts.tv_sec = ns / 1000000000LL;
  ts.tv_nsec = ns % 1000000000LL;
  nanosleep(&ts, NULL);
}

/* 절대 시각까지 잔다. 주기적으로 핀을 토글할 때 오차가 쌓이지 않는다. */
static void sleep_until(long long t) {
  struct timespec ts;
  ts.tv_sec = t / 1000000000LL;
  ts.tv_nsec = t % 1000000000LL;
  clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
}

/* ===================== GPIO (libgpiod v2) ===================== */

typedef struct {
  struct gpiod_line_request* req;  /* NULL이면 사용할 수 없는 핀 */
  unsigned offset;
} Pin;

enum PinMode { PIN_OUTPUT, PIN_INPUT_PULL_UP, PIN_INPUT_EDGES };

static struct gpiod_chip* g_chip;

/* 핀 하나를 요청한다. 스레드마다 자기 핀만 만지도록 핀마다 따로 요청한다. */
static Pin pin_open(unsigned offset, enum PinMode mode) {
  Pin pin = {NULL, offset};
  if (g_chip == NULL) return pin;

  struct gpiod_line_settings* settings = gpiod_line_settings_new();
  struct gpiod_line_config* config = gpiod_line_config_new();
  struct gpiod_request_config* request = gpiod_request_config_new();

  if (settings != NULL && config != NULL && request != NULL) {
    int ok;
    if (mode == PIN_OUTPUT) {
      ok = gpiod_line_settings_set_direction(
               settings, GPIOD_LINE_DIRECTION_OUTPUT) == 0 &&
           gpiod_line_settings_set_output_value(
               settings, GPIOD_LINE_VALUE_INACTIVE) == 0;
    } else {
      ok = gpiod_line_settings_set_direction(
               settings, GPIOD_LINE_DIRECTION_INPUT) == 0;
      if (ok && mode == PIN_INPUT_PULL_UP)
        ok = gpiod_line_settings_set_bias(settings,
                                          GPIOD_LINE_BIAS_PULL_UP) == 0;
      if (ok && mode == PIN_INPUT_EDGES)
        ok = gpiod_line_settings_set_edge_detection(
                 settings, GPIOD_LINE_EDGE_BOTH) == 0;
    }
    if (ok && gpiod_line_config_add_line_settings(config, &offset, 1,
                                                   settings) == 0) {
      gpiod_request_config_set_consumer(request, "piano");
      pin.req = gpiod_chip_request_lines(g_chip, request, config);
    }
  }

  if (request != NULL) gpiod_request_config_free(request);
  if (config != NULL) gpiod_line_config_free(config);
  if (settings != NULL) gpiod_line_settings_free(settings);

  if (pin.req == NULL) fprintf(stderr, "GPIO %u 요청 실패\n", offset);
  return pin;
}

static void pin_close(Pin* pin) {
  if (pin->req != NULL) gpiod_line_request_release(pin->req);
  pin->req = NULL;
}

static void pin_write(const Pin* pin, int value) {
  if (pin->req == NULL) return;
  gpiod_line_request_set_value(
      pin->req, pin->offset,
      value ? GPIOD_LINE_VALUE_ACTIVE : GPIOD_LINE_VALUE_INACTIVE);
}

/* 0, 1, 실패하면 -1 */
static int pin_read(const Pin* pin) {
  if (pin->req == NULL) return -1;
  enum gpiod_line_value v = gpiod_line_request_get_value(pin->req, pin->offset);
  return v == GPIOD_LINE_VALUE_ERROR ? -1 : (int)v;
}

static Pin g_trig[SIDES], g_echo[SIDES], g_led[SIDES], g_buzzer[SIDES];
static Pin g_button;

/* ===================== hand.txt 읽기 ===================== */

typedef struct {
  int found;
  Point pt[POINTS];
} HandSample;

/* hand.txt를 한 번 읽는다. 끝까지 제대로 읽었으면 1.
 * 모델이 파일을 쓰는 도중에 읽으면 줄이 잘려 있으므로 그때는 0. */
static int read_hand_file(long* seq, HandSample out[SIDES]) {
  char buf[4096];
  FILE* f = fopen(HAND_PATH, "r");
  if (f == NULL) return 0;
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';

  char* save = NULL;
  char* line = strtok_r(buf, "\r\n", &save);
  long s;
  int hands;
  if (line == NULL || sscanf(line, "seq %ld", &s) != 1) return 0;
  line = strtok_r(NULL, "\r\n", &save);
  if (line == NULL || sscanf(line, "hands %d", &hands) != 1) return 0;
  if (hands < 0 || hands > 2) return 0;

  memset(out, 0, sizeof(HandSample) * SIDES);
  for (int h = 0; h < hands; ++h) {
    line = strtok_r(NULL, "\r\n", &save);
    if (line == NULL) return 0;

    char label[16];
    int used = 0;
    if (sscanf(line, "%15s%n", label, &used) != 1) return 0;
    int side = -1;
    if (strcmp(label, "Left") == 0) side = LEFT;
    if (strcmp(label, "Right") == 0) side = RIGHT;
    if (side < 0) return 0;

    Point pt[POINTS];
    const char* p = line + used;
    for (int i = 0; i < POINTS; ++i) {
      if (sscanf(p, " %f,%f,%f%n", &pt[i].x, &pt[i].y, &pt[i].z, &used) != 3)
        return 0;
      p += used;
    }

    if (out[side].found) continue;  /* 같은 손이 두 번 잡히면 첫 번째만 */
    out[side].found = 1;
    memcpy(out[side].pt, pt, sizeof(pt));
  }
  *seq = s;
  return 1;
}

/* ===================== 손가락 눌림 판별 ===================== */

static float point_dist(const Point* a, const Point* b) {
  float dx = (a->x - b->x) * kAspect;
  float dy = a->y - b->y;
  return sqrtf(dx * dx + dy * dy);
}

/* f번을 뺀 나머지 네 값의 중간값 */
static float median_of_others(const float v[FINGERS], int skip) {
  float a[FINGERS - 1];
  int n = 0;
  for (int f = 0; f < FINGERS; ++f)
    if (f != skip) a[n++] = v[f];
  for (int i = 1; i < n; ++i)
    for (int j = i; j > 0 && a[j - 1] > a[j]; --j) {
      float t = a[j];
      a[j] = a[j - 1];
      a[j - 1] = t;
    }
  return (a[1] + a[2]) * 0.5f;
}

static const char* const kFingerName[FINGERS] = {"엄지", "검지", "중지", "약지",
                                                 "소지"};

static int pressed_finger(const Hand* h) {
  for (int f = 0; f < FINGERS; ++f)
    if (h->pressed[f]) return f;
  return -1;
}

static void release_finger(int side, Hand* h, const char* why) {
  int f = pressed_finger(h);
  if (f < 0) return;
  h->pressed[f] = 0;
  printf("[%s] %s 뗌%s\n", kSideName[side], kFingerName[f], why);
}

/* 새 프레임 하나로 손 상태를 갱신한다. 눌림/뗌이 바뀌면 로그를 남긴다. */
static void update_hand(int side, const HandSample* s, unsigned long* order,
                        long long now) {
  Hand* h = &g_data.hand[side];

  if (!s->found) {
    h->present = 0;
    if (now - h->last_seen > kLostReleaseNs) release_finger(side, h, " (손 놓침)");
    if (h->tracking && now - h->last_seen > kLostGraceNs) {
      printf("[%s] 손 사라짐\n", kSideName[side]);
      memset(h, 0, sizeof(*h));
    }
    return;
  }

  /* 새로 들어온 손이면 처음부터, 잠깐 끊겼던 손이면 이어서 본다 */
  if (!h->tracking) {
    printf("[%s] 손 감지\n", kSideName[side]);
    memset(h, 0, sizeof(*h));
    h->tracking = 1;
    h->appeared_at = now;
    h->scale = point_dist(&s->pt[5], &s->pt[17]);
  }
  h->present = 1;
  h->last_seen = now;
  memcpy(h->pt, s->pt, sizeof(h->pt));

  /* 뿌리 폭이 갑자기 크게 바뀐 프레임은 인식 오류로 보고 건너뛴다 */
  float width = point_dist(&s->pt[5], &s->pt[17]);
  int glitch = fabsf(width - h->scale) > kScaleGlitch * h->scale;
  h->scale += (width - h->scale) * 0.2f;
  if (glitch || h->scale < 1e-3f) return;

  float height[FINGERS], rel[FINGERS];
  for (int f = 0; f < FINGERS; ++f)
    height[f] = (s->pt[kTip[f]].y - s->pt[kBase[f]].y) / h->scale;
  for (int f = 0; f < FINGERS; ++f)
    rel[f] = height[f] - median_of_others(height, f);

  /* 들어온 직후에는 기준을 지금 자세에 그대로 맞추기만 한다 */
  if (now - h->appeared_at < kSettleNs) {
    for (int f = 0; f < FINGERS; ++f) {
      h->baseline[f] = rel[f];
      h->score[f] = 0;
    }
    return;
  }

  int best = 0;
  for (int f = 0; f < FINGERS; ++f) {
    h->score[f] = rel[f] - h->baseline[f];
    if (h->score[f] > h->score[best]) best = f;
  }

  int cur = pressed_finger(h);
  if (cur >= 0 && h->score[cur] < kReleaseScore) {
    release_finger(side, h, "");
    cur = -1;
  }
  int take = 0;
  if (cur < 0)
    take = h->score[best] > kPressScore;
  else if (best != cur)
    take = h->score[best] > kPressScore &&
           h->score[best] > h->score[cur] + kSwitchMargin;
  if (take) {
    if (cur >= 0) release_finger(side, h, " (다른 손가락으로 바뀜)");
    h->pressed[best] = 1;
    h->press_order[best] = ++*order;
    printf("[%s] %s 눌림 (점수 %.2f)\n", kSideName[side], kFingerName[best],
           h->score[best]);
  }

  /* 안 눌린 손가락만 기준을 천천히 현재 자세로 따라가게 한다 */
  for (int f = 0; f < FINGERS; ++f)
    if (!h->pressed[f])
      h->baseline[f] += (rel[f] - h->baseline[f]) * kBaselineFollow;
}

/* ===================== 소리 ===================== */

static int note_freq(int octave, int key) {
  int midi = 12 * (octave + 1) + kSemitone[key];
  return (int)lroundf(440.0f * powf(2.0f, (midi - 69) / 12.0f));
}

/* 지금 눌린 손가락의 건반. 한 손에 한 손가락만 눌리므로 하나뿐이다. */
static int sounding_key(int side) {
  const Hand* h = &g_data.hand[side];
  int best = -1;
  unsigned long best_order = 0;
  for (int f = 0; f < FINGERS; ++f) {
    if (h->pressed[f] && h->press_order[f] > best_order) {
      best_order = h->press_order[f];
      best = f;
    }
  }
  return best < 0 ? -1 : kFingerKey[side][best];
}

/* 거리로 LED 밝기(0~100)를 정한다. 가까울수록 밝다. */
static int led_brightness(float distance) {
  if (distance < 0) return 0;
  float t = (kLedFar - distance) / (kLedFar - kLedNear);
  if (t < 0) t = 0;
  if (t > 1) t = 1;
  return (int)lroundf(t * 100.0f);
}

/* 손 상태, 거리, 전원으로 부저 음과 LED 밝기를 다시 계산한다.
 * g_lock을 잡은 채로 부른다. */
static void update_outputs_locked(void) {
  for (int side = 0; side < SIDES; ++side) {
    int key = sounding_key(side);
    int octave = kBaseOctave[side] + g_data.level[side];
    int freq = 0;
    if (g_data.power && key >= 0) freq = note_freq(octave, key);
    int led = g_data.power ? led_brightness(g_data.distance[side]) : 0;

    if (freq != g_data.freq[side] && freq > 0)
      printf("[%s] %s%d (%d Hz)\n", kSideName[side], kKeyName[key], octave,
             freq);
    g_data.key[side] = key;
    g_data.octave[side] = octave;
    __atomic_store_n(&g_data.freq[side], freq, __ATOMIC_RELAXED);
    __atomic_store_n(&g_data.led[side], led, __ATOMIC_RELAXED);
  }
}

/* ===================== 초음파 거리센서 ===================== */

static struct gpiod_edge_event_buffer* g_echo_events[SIDES];

/* 한 번 측정해서 cm를 돌려준다. 실패하면 -1.
 * ECHO의 올라감/내려감 시각을 커널이 찍어준 타임스탬프로 재기 때문에
 * 바쁜 대기 없이도 정확하다. */
static float sonar_measure(int side) {
  const Pin* trig = &g_trig[side];
  const Pin* echo = &g_echo[side];
  struct gpiod_edge_event_buffer* events = g_echo_events[side];
  if (trig->req == NULL || echo->req == NULL || events == NULL) return -1;

  /* 지난 측정에서 남은 이벤트를 비운다 */
  while (gpiod_line_request_wait_edge_events(echo->req, 0) > 0)
    gpiod_line_request_read_edge_events(echo->req, events, 16);

  pin_write(trig, 1);
  sleep_ns(10000);  /* 10us 이상 */
  pin_write(trig, 0);

  const long long deadline = now_ns() + 30000000LL;  /* 30ms = 약 5m */
  uint64_t rise = 0;
  while (1) {
    long long left = deadline - now_ns();
    if (left <= 0) return -1;
    if (gpiod_line_request_wait_edge_events(echo->req, left) <= 0) return -1;
    int n = gpiod_line_request_read_edge_events(echo->req, events, 16);
    if (n < 0) return -1;
    for (int i = 0; i < n; ++i) {
      struct gpiod_edge_event* ev = gpiod_edge_event_buffer_get_event(events, i);
      uint64_t ts = gpiod_edge_event_get_timestamp_ns(ev);
      if (gpiod_edge_event_get_event_type(ev) == GPIOD_EDGE_EVENT_RISING_EDGE) {
        rise = ts;
      } else if (rise != 0) {
        /* 소리가 1cm를 왕복하는 데 약 58.3us */
        return (float)((ts - rise) / 1000.0 / 58.3);
      }
    }
  }
}

static float median3(float a, float b, float c) {
  if (a > b) { float t = a; a = b; b = t; }
  if (b > c) { float t = b; b = c; c = t; }
  if (a > b) { float t = a; a = b; b = t; }
  return b;
}

static int raw_level(float d) {
  int level = 0;
  for (int i = 0; i < LEVELS - 1; ++i)
    if (d < kLevelEdge[i]) level = i + 1;
  return level;
}

/* 경계 근처에서 단계가 왔다 갔다 하지 않도록, 경계를 kLevelHysteresis만큼
 * 넘어갔을 때만 단계를 바꾼다. */
static int distance_level(float d, int prev) {
  if (d < 0) return 0;
  int level = raw_level(d);
  if (level > prev && raw_level(d + kLevelHysteresis) <= prev) return prev;
  if (level < prev && raw_level(d - kLevelHysteresis) >= prev) return prev;
  return level;
}

/* 좌우 센서를 번갈아 측정한다. 동시에 쏘면 서로의 반사파를 받는다. */
static void* sonar_thread(void* arg) {
  (void)arg;
  float history[SIDES][3];
  for (int s = 0; s < SIDES; ++s)
    for (int i = 0; i < 3; ++i) history[s][i] = -1;
  int slot = 0;

  while (!g_stop) {
    for (int side = 0; side < SIDES && !g_stop; ++side) {
      float d = sonar_measure(side);
      /* 실패는 아주 먼 값으로 두고 최근 3번의 중간값을 쓴다 */
      history[side][slot] = (d < 2.0f || d > kMaxDistance) ? 1000.0f : d;
      float m = median3(history[side][0], history[side][1], history[side][2]);
      if (m > kMaxDistance) m = -1;

      pthread_mutex_lock(&g_lock);
      int level = distance_level(m, g_data.level[side]);
      if (level != g_data.level[side])
        printf("[%s] 거리 %.1fcm -> %d단계\n", kSideName[side], m, level);
      g_data.distance[side] = m;
      g_data.level[side] = level;
      update_outputs_locked();
      pthread_mutex_unlock(&g_lock);

      sleep_ns(30000000LL);  /* 잔향이 사라질 때까지 30ms */
    }
    slot = (slot + 1) % 3;
  }
  return NULL;
}

/* ===================== LED (소프트웨어 PWM) ===================== */

/* 200Hz로 두 LED를 같이 켜고, 밝기만큼 지난 뒤 끈다. */
static void* led_thread(void* arg) {
  (void)arg;
  const long long period = 5000000LL;  /* 5ms */
  long long start = now_ns();

  while (!g_stop) {
    long long on_ns[SIDES];
    for (int side = 0; side < SIDES; ++side) {
      int pct = __atomic_load_n(&g_data.led[side], __ATOMIC_RELAXED);
      /* 눈은 밝기를 선형으로 느끼지 않아서 제곱으로 보정 */
      on_ns[side] = period * pct * pct / 10000;
      pin_write(&g_led[side], on_ns[side] > 0);
    }

    int first = on_ns[LEFT] <= on_ns[RIGHT] ? LEFT : RIGHT;
    int order[SIDES] = {first, 1 - first};
    for (int i = 0; i < SIDES; ++i) {
      int side = order[i];
      if (on_ns[side] > 0 && on_ns[side] < period) {
        sleep_until(start + on_ns[side]);
        pin_write(&g_led[side], 0);
      }
    }

    start += period;
    if (now_ns() > start + period) start = now_ns();  /* 밀렸으면 다시 맞춤 */
    sleep_until(start);
  }

  for (int side = 0; side < SIDES; ++side) pin_write(&g_led[side], 0);
  return NULL;
}

/* ===================== 부저 (사각파) ===================== */

/* 패시브 부저에 원하는 주파수의 사각파를 직접 만들어 보낸다.
 * 좌우 부저가 각자 스레드 하나씩 쓴다. */
static void* buzzer_thread(void* arg) {
  const int side = (int)(intptr_t)arg;
  const Pin* pin = &g_buzzer[side];
  int level = 0;
  long long next = now_ns();

  while (!g_stop) {
    int freq = __atomic_load_n(&g_data.freq[side], __ATOMIC_RELAXED);
    if (freq <= 0) {
      if (level) pin_write(pin, 0);
      level = 0;
      sleep_ns(2000000LL);
      next = now_ns();
      continue;
    }

    long long half = 500000000LL / freq;
    level = !level;
    pin_write(pin, level);
    next += half;
    long long now = now_ns();
    if (now > next + 4 * half) next = now;  /* 많이 밀렸으면 다시 맞춤 */
    sleep_until(next);
  }

  pin_write(pin, 0);
  return NULL;
}

/* ===================== 버튼 ===================== */

/* 버튼이 새로 눌린 순간에만 1. 내부 풀업이라 누르면 0이 읽힌다.
 * 30ms 동안 값이 그대로일 때만 인정해서 접점 떨림을 거른다. */
static int button_pressed(void) {
  static int stable = 1, last = 1;
  static long long changed_at = 0;
  int raw = pin_read(&g_button);
  if (raw < 0) return 0;

  long long now = now_ns();
  if (raw != last) {
    last = raw;
    changed_at = now;
    return 0;
  }
  if (raw != stable && now - changed_at > 30000000LL) {
    stable = raw;
    return stable == 0;
  }
  return 0;
}

/* ===================== 웹에 보낼 상태 ===================== */

static void json_append(char* buf, size_t cap, size_t* len, const char* fmt,
                        ...) {
  if (*len >= cap) return;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf + *len, cap - *len, fmt, ap);
  va_end(ap);
  if (n > 0) *len += (size_t)n;
  if (*len >= cap) *len = cap - 1;
}

/* 웹 스레드가 /state 요청마다 부른다. 상태를 복사해 두고 잠금을 바로 푼다.
 *   sides[i].pressed: 손가락 순서(엄지~소지), 화면 손끝 표시용
 *   sides[i].down:    건반 순서(도~솔), 건반 표시용 */
static size_t state_json(char* buf, size_t cap) {
  pthread_mutex_lock(&g_lock);
  PianoData d = g_data;
  pthread_mutex_unlock(&g_lock);

  size_t len = 0;
  json_append(buf, cap, &len, "{\"power\":%d,\"seq\":%ld,\"sides\":[",
              d.power, d.seq);
  for (int side = 0; side < SIDES; ++side) {
    const Hand* h = &d.hand[side];
    int down[FINGERS] = {0, 0, 0, 0, 0};
    float score[FINGERS] = {0, 0, 0, 0, 0};
    for (int f = 0; f < FINGERS; ++f) {
      if (h->pressed[f]) down[kFingerKey[side][f]] = 1;
      if (h->present) score[kFingerKey[side][f]] = h->score[f];
    }

    json_append(buf, cap, &len,
                "%s{\"name\":\"%s\",\"present\":%d,\"dist\":%.1f,"
                "\"level\":%d,\"octave\":%d,\"led\":%d,\"key\":%d,\"freq\":%d,",
                side ? "," : "", kSideName[side], h->present,
                d.distance[side], d.level[side], d.octave[side], d.led[side],
                d.key[side], d.freq[side]);

    json_append(buf, cap, &len, "\"keys\":[");
    for (int k = 0; k < FINGERS; ++k)
      json_append(buf, cap, &len, "%s\"%s%d\"", k ? "," : "", kKeyName[k],
                  d.octave[side]);
    json_append(buf, cap, &len, "],\"down\":[");
    for (int k = 0; k < FINGERS; ++k)
      json_append(buf, cap, &len, "%s%d", k ? "," : "", down[k]);
    json_append(buf, cap, &len, "],\"score\":[");
    for (int k = 0; k < FINGERS; ++k)
      json_append(buf, cap, &len, "%s%.2f", k ? "," : "", score[k]);
    json_append(buf, cap, &len, "],\"press\":%.2f,\"pressed\":[", kPressScore);
    for (int f = 0; f < FINGERS; ++f)
      json_append(buf, cap, &len, "%s%d", f ? "," : "", h->pressed[f]);
    json_append(buf, cap, &len, "],\"pts\":[");
    for (int i = 0; h->present && i < POINTS; ++i)
      json_append(buf, cap, &len, "%s[%.4f,%.4f]", i ? "," : "", h->pt[i].x,
                  h->pt[i].y);
    json_append(buf, cap, &len, "]}");
  }
  json_append(buf, cap, &len, "]}");
  return len;
}

/* ===================== 메인 ===================== */

static void handle_stop(int sig) {
  (void)sig;
  g_stop = 1;
}

int main(void) {
  signal(SIGINT, handle_stop);
  signal(SIGTERM, handle_stop);
  signal(SIGHUP, handle_stop);
  signal(SIGPIPE, SIG_IGN);  /* 브라우저가 먼저 끊어도 죽지 않게 */
  setvbuf(stdout, NULL, _IOLBF, 0);  /* log.txt에 줄 단위로 바로 남게 */

  /* GPIO를 못 열어도 웹 화면은 볼 수 있게 계속 실행한다 */
  g_chip = gpiod_chip_open(GPIO_CHIP);
  if (g_chip == NULL) fprintf(stderr, "%s 열기 실패, 하드웨어 없이 실행\n", GPIO_CHIP);
  for (int side = 0; side < SIDES; ++side) {
    g_trig[side] = pin_open(kTrigPin[side], PIN_OUTPUT);
    g_echo[side] = pin_open(kEchoPin[side], PIN_INPUT_EDGES);
    g_led[side] = pin_open(kLedPin[side], PIN_OUTPUT);
    g_buzzer[side] = pin_open(kBuzzerPin[side], PIN_OUTPUT);
    g_echo_events[side] = gpiod_edge_event_buffer_new(16);
    g_data.distance[side] = -1;
    g_data.key[side] = -1;
  }
  g_button = pin_open(kButtonPin, PIN_INPUT_PULL_UP);
  g_data.power = kStartPower;
  printf("손가락 피아노 시작 (전원 %s)\n", g_data.power ? "켜짐" : "꺼짐");

  if (!web_start(WEB_PORT, state_json))
    fprintf(stderr, "웹 서버 시작 실패 (포트 %d)\n", WEB_PORT);

  pthread_t sonar, led, buzzer[SIDES];
  pthread_create(&sonar, NULL, sonar_thread, NULL);
  pthread_create(&led, NULL, led_thread, NULL);
  for (int side = 0; side < SIDES; ++side)
    pthread_create(&buzzer[side], NULL, buzzer_thread, (void*)(intptr_t)side);

  long last_seq = -1;
  long long last_new = now_ns();
  unsigned long order = 0;

  while (!g_stop) {
    HandSample sample[SIDES];
    long seq = 0;
    long long now = now_ns();

    if (button_pressed()) {
      pthread_mutex_lock(&g_lock);
      g_data.power = !g_data.power;
      printf("전원 %s\n", g_data.power ? "켜짐" : "꺼짐");
      update_outputs_locked();
      pthread_mutex_unlock(&g_lock);
    }

    if (read_hand_file(&seq, sample) && seq != last_seq) {
      last_seq = seq;
      last_new = now;
      pthread_mutex_lock(&g_lock);
      g_data.seq = seq;
      for (int side = 0; side < SIDES; ++side)
        update_hand(side, &sample[side], &order, now);
      update_outputs_locked();
      pthread_mutex_unlock(&g_lock);
    } else if (now - last_new > kHandStaleNs) {
      /* 모델이 멈췄으면 손이 없는 것으로 처리해서 소리를 끈다 */
      HandSample none[SIDES];
      memset(none, 0, sizeof(none));
      pthread_mutex_lock(&g_lock);
      for (int side = 0; side < SIDES; ++side)
        update_hand(side, &none[side], &order, now);
      update_outputs_locked();
      pthread_mutex_unlock(&g_lock);
    }

    sleep_ns(5000000LL);  /* 5ms */
  }

  /* 종료: 스레드가 핀을 끄고 나오면 핀을 반납한다 */
  printf("종료\n");
  pthread_join(sonar, NULL);
  pthread_join(led, NULL);
  for (int side = 0; side < SIDES; ++side) pthread_join(buzzer[side], NULL);
  for (int side = 0; side < SIDES; ++side) {
    pin_close(&g_trig[side]);
    pin_close(&g_echo[side]);
    pin_close(&g_led[side]);
    pin_close(&g_buzzer[side]);
    if (g_echo_events[side] != NULL)
      gpiod_edge_event_buffer_free(g_echo_events[side]);
  }
  pin_close(&g_button);
  if (g_chip != NULL) gpiod_chip_close(g_chip);
  return 0;
}
