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

#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ===================== 설정 ===================== */

#define HAND_PATH "/home/ubuntu/model/run/hand.txt"

enum { LEFT = 0, RIGHT = 1, SIDES = 2 };
enum { FINGERS = 5, POINTS = 21 };

static const char* const kSideName[SIDES] = {"Left", "Right"};

/* 손가락 순서: 0 엄지, 1 검지, 2 중지, 3 약지, 4 소지 */
static const int kTip[FINGERS] = {4, 8, 12, 16, 20};  /* 손끝 */
static const int kBase[FINGERS] = {2, 5, 9, 13, 17};  /* 손가락 뿌리 관절 */

/* 손끝이 평소 위치(기준)보다 손 크기 대비 이만큼 내려가면 눌림, 이만큼
 * 돌아오면 뗌. 두 값을 다르게 둬서 경계에서 소리가 떨리지 않게 한다. */
static const float kPressDrop[FINGERS] = {0.18f, 0.25f, 0.25f, 0.25f, 0.22f};
static const float kReleaseDrop[FINGERS] = {0.10f, 0.15f, 0.15f, 0.15f, 0.13f};

/* 손가락이 안 눌린 동안 기준을 현재 자세 쪽으로 따라가게 하는 비율 */
static const float kBaselineFollowUp = 0.20f;    /* 더 펴졌을 때 */
static const float kBaselineFollowDown = 0.03f;  /* 살짝 굽었을 때 */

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
  int present;                         /* 지금 화면에 있는지 */
  Point pt[POINTS];
  float ext[FINGERS];                  /* 손가락이 펴진 정도 (손 크기 대비) */
  float baseline[FINGERS];             /* 평소 펴진 정도 */
  int pressed[FINGERS];
  unsigned long press_order[FINGERS];  /* 나중에 누른 손가락일수록 큼 */
} Hand;

typedef struct {
  long seq;
  Hand hand[SIDES];
  int level[SIDES];   /* 거리 단계, 가까울수록 큼 */
  int key[SIDES];     /* 지금 울리는 건반 0~4, 없으면 -1 */
  int octave[SIDES];
  int freq[SIDES];    /* Hz, 0이면 무음 */
} PianoData;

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

/* 손가락마다 "손끝이 뿌리 관절보다 손가락 방향으로 얼마나 나가 있는지"를
 * 손 크기로 나눈 값. 손가락을 내리면(굽히면) 이 값이 줄어든다.
 * 손 방향(손목 -> 중지 뿌리) 기준이라 손이 기울어도, 손 크기로 나눴으니
 * 카메라에서 멀어져도 같은 기준으로 비교된다. */
static void finger_extension(const Point* pt, float ext[FINGERS]) {
  float ax = pt[9].x - pt[0].x;
  float ay = pt[9].y - pt[0].y;
  float len = sqrtf(ax * ax + ay * ay);
  if (len < 1e-4f) {
    for (int f = 0; f < FINGERS; ++f) ext[f] = 0.0f;
    return;
  }
  ax /= len;
  ay /= len;
  for (int f = 0; f < FINGERS; ++f) {
    float dx = pt[kTip[f]].x - pt[kBase[f]].x;
    float dy = pt[kTip[f]].y - pt[kBase[f]].y;
    ext[f] = (dx * ax + dy * ay) / len;
  }
}

/* 새 프레임 하나로 손 상태를 갱신한다. 눌림/뗌이 바뀌면 로그를 남긴다. */
static void update_hand(int side, const HandSample* s, unsigned long* order) {
  Hand* h = &g_data.hand[side];
  if (!s->found) {
    if (h->present) printf("[%s] 손 사라짐\n", kSideName[side]);
    memset(h, 0, sizeof(*h));
    return;
  }

  float ext[FINGERS];
  finger_extension(s->pt, ext);

  if (!h->present) {
    /* 손이 새로 들어오면 지금 자세를 평소 자세로 삼는다 */
    printf("[%s] 손 감지\n", kSideName[side]);
    memset(h, 0, sizeof(*h));
    for (int f = 0; f < FINGERS; ++f) h->baseline[f] = ext[f];
    h->present = 1;
  }
  memcpy(h->pt, s->pt, sizeof(h->pt));

  for (int f = 0; f < FINGERS; ++f) {
    float drop = h->baseline[f] - ext[f];
    if (!h->pressed[f]) {
      if (drop > kPressDrop[f]) {
        h->pressed[f] = 1;
        h->press_order[f] = ++*order;
        printf("[%s] 손가락 %d 눌림 (%.2f)\n", kSideName[side], f, drop);
      } else {
        float k = ext[f] > h->baseline[f] ? kBaselineFollowUp
                                          : kBaselineFollowDown;
        h->baseline[f] += (ext[f] - h->baseline[f]) * k;
      }
    } else if (drop < kReleaseDrop[f]) {
      h->pressed[f] = 0;
    }
    h->ext[f] = ext[f];
  }
}

/* ===================== 소리 ===================== */

static int note_freq(int octave, int key) {
  int midi = 12 * (octave + 1) + kSemitone[key];
  return (int)lroundf(440.0f * powf(2.0f, (midi - 69) / 12.0f));
}

/* 한 손에서 여러 손가락이 눌려 있으면 가장 나중에 누른 손가락의 건반.
 * 부저 하나는 한 번에 한 음만 낼 수 있다. */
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

/* 손 상태와 거리 단계로 출력할 음을 다시 계산한다. g_lock을 잡고 부른다. */
static void update_outputs_locked(void) {
  for (int side = 0; side < SIDES; ++side) {
    int key = sounding_key(side);
    int octave = kBaseOctave[side] + g_data.level[side];
    int freq = key >= 0 ? note_freq(octave, key) : 0;
    g_data.key[side] = key;
    g_data.octave[side] = octave;
    if (freq != g_data.freq[side] && key >= 0)
      printf("[%s] %s%d (%d Hz)\n", kSideName[side], kKeyName[key], octave,
             freq);
    g_data.freq[side] = freq;
  }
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
  setvbuf(stdout, NULL, _IOLBF, 0);  /* log.txt에 줄 단위로 바로 남게 */

  long last_seq = -1;
  long long last_new = now_ns();
  unsigned long order = 0;

  while (!g_stop) {
    HandSample sample[SIDES];
    long seq = 0;
    long long now = now_ns();

    if (read_hand_file(&seq, sample) && seq != last_seq) {
      last_seq = seq;
      last_new = now;
      pthread_mutex_lock(&g_lock);
      g_data.seq = seq;
      for (int side = 0; side < SIDES; ++side)
        update_hand(side, &sample[side], &order);
      update_outputs_locked();
      pthread_mutex_unlock(&g_lock);
    } else if (now - last_new > kHandStaleNs) {
      /* 모델이 멈췄으면 손이 없는 것으로 처리해서 소리를 끈다 */
      HandSample none[SIDES];
      memset(none, 0, sizeof(none));
      pthread_mutex_lock(&g_lock);
      for (int side = 0; side < SIDES; ++side)
        update_hand(side, &none[side], &order);
      update_outputs_locked();
      pthread_mutex_unlock(&g_lock);
    }

    sleep_ns(5000000LL);  /* 5ms */
  }
  return 0;
}
