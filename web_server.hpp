#ifndef WEB_SERVER_HPP_
#define WEB_SERVER_HPP_

// 손가락 피아노 웹 화면 (C 스타일로 작성)
//
//   GET /          화면 HTML. 아래 두 주소를 계속 받아서 그린다.
//   GET /frame.jpg 카메라 화면 (모델이 갱신하는 frame.jpg 그대로)
//   GET /state     손 좌표, 눌린 건반, 거리, 옥타브 (JSON)
//
// 손 좌표는 브라우저 canvas에서 카메라 화면 위에 겹쳐 그린다. 서버에서
// JPEG를 풀고 다시 압축하지 않아도 되니 Pi의 CPU를 아낄 수 있다.

#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define WEB_FRAME_PATH "/home/ubuntu/model/run/frame.jpg"

/* /state 요청 때 부르는 함수. buf에 JSON을 쓰고 길이를 돌려준다. */
typedef size_t (*WebStateFn)(char* buf, size_t cap);
static WebStateFn g_web_state;

static const char kWebPage[] =
    "<!doctype html><html lang=ko><head><meta charset=utf-8>\n"
    "<meta name=viewport content='width=device-width,initial-scale=1'>\n"
    "<title>Finger Piano</title>\n"
    "<style>\n"
    "*{box-sizing:border-box}\n"
    "body{margin:0;background:#111418;color:#e8eaed;font:15px system-ui,sans-serif}\n"
    "header{display:flex;align-items:center;gap:12px;padding:12px 20px;border-bottom:1px solid #262b33}\n"
    "h1{font-size:18px;margin:0;font-weight:600}\n"
    ".badge{padding:3px 10px;border-radius:999px;font-size:13px;font-weight:600}\n"
    ".on{background:#1f6f43;color:#d9fbe6}.off{background:#3a3f47;color:#aab}.lost{background:#7a2a2a;color:#fdd}\n"
    "main{max-width:1100px;margin:0 auto;padding:16px 20px;display:grid;gap:16px}\n"
    "#view{display:block;margin:0 auto;max-width:100%;max-height:58vh;background:#000;border-radius:10px}\n"
    ".sides{display:grid;grid-template-columns:1fr 1fr;gap:16px}\n"
    ".side{background:#1a1e24;border:1px solid #262b33;border-radius:10px;padding:14px}\n"
    ".side h2{margin:0 0 10px;font-size:16px;display:flex;justify-content:space-between}\n"
    ".meta{display:flex;gap:16px;font-size:13px;color:#aab2bd;margin-bottom:10px}\n"
    ".meta b{color:#e8eaed;font-variant-numeric:tabular-nums}\n"
    ".bar{height:8px;background:#262b33;border-radius:4px;overflow:hidden;margin-bottom:12px}\n"
    ".bar i{display:block;height:100%;width:0;transition:width .1s}\n"
    ".keys{display:grid;grid-template-columns:repeat(5,1fr);gap:4px}\n"
    ".key{height:90px;background:#f4f4f0;color:#333;border-radius:0 0 6px 6px;display:flex;\n"
    "align-items:flex-end;justify-content:center;padding-bottom:8px;font-weight:600;transition:background .05s}\n"
    ".key{position:relative;overflow:hidden;flex-direction:column;align-items:center;justify-content:flex-end}\n"
    ".key span{position:relative}.key .sv{font-size:11px;font-weight:400;opacity:.7;margin-bottom:4px}\n"
    ".key .sc{position:absolute;left:0;right:0;bottom:0;background:#0001;border-top:2px dashed #0003}\n"
    ".key.hot .sc{background:#ffb30033}\n"
    ".key.down{background:#9aa3ad}.key.sound{color:#fff}\n"
    "#L .key.sound{background:#2f9fd8}#R .key.sound{background:#e8833a}\n"
    "#L .bar i{background:#2f9fd8}#R .bar i{background:#e8833a}\n"
    "@media(max-width:700px){.sides{grid-template-columns:1fr}}\n"
    "</style></head><body>\n"
    "<header><h1>Finger Piano</h1><span id=power class='badge off'>OFF</span></header>\n"
    "<main><canvas id=view width=640 height=480></canvas>\n"
    "<div class=sides>\n"
    "<section class=side id=L><h2><span>왼손</span><span class=hz></span></h2>\n"
    "<div class=meta><span>거리 <b class=dist>--</b></span><span>단계 <b class=lv>-</b></span>\n"
    "<span>옥타브 <b class=oct>-</b></span><span>LED <b class=led>0</b>%</span></div>\n"
    "<div class=bar><i></i></div><div class=keys></div></section>\n"
    "<section class=side id=R><h2><span>오른손</span><span class=hz></span></h2>\n"
    "<div class=meta><span>거리 <b class=dist>--</b></span><span>단계 <b class=lv>-</b></span>\n"
    "<span>옥타브 <b class=oct>-</b></span><span>LED <b class=led>0</b>%</span></div>\n"
    "<div class=bar><i></i></div><div class=keys></div></section>\n"
    "</div></main>\n"
    "<script>\n"
    "const LINKS=[[0,1],[1,2],[2,3],[3,4],[0,5],[5,6],[6,7],[7,8],[5,9],[9,10],[10,11],[11,12],\n"
    "[9,13],[13,14],[14,15],[15,16],[13,17],[0,17],[17,18],[18,19],[19,20]];\n"
    "const TIPS=[4,8,12,16,20];\n"
    "const COLOR=['#2f9fd8','#e8833a'];\n"
    "const cv=document.getElementById('view'),ctx=cv.getContext('2d');\n"
    "let frame=null,state=null,lastOk=0;\n"
    "for(const id of ['L','R']){const k=document.querySelector('#'+id+' .keys');\n"
    "for(let i=0;i<5;i++){const d=document.createElement('div');d.className='key';k.appendChild(d);}}\n"
    "function draw(){\n"
    "  if(frame){if(cv.width!==frame.naturalWidth){cv.width=frame.naturalWidth;cv.height=frame.naturalHeight;}\n"
    "    ctx.drawImage(frame,0,0);}\n"
    "  else{ctx.fillStyle='#000';ctx.fillRect(0,0,cv.width,cv.height);}\n"
    "  if(!state)return;\n"
    "  const w=cv.width,h=cv.height;\n"
    "  state.sides.forEach((s,i)=>{\n"
    "    if(!s.present)return;\n"
    "    const p=s.pts.map(q=>[q[0]*w,q[1]*h]);\n"
    "    ctx.lineWidth=Math.max(2,w/320);ctx.strokeStyle=COLOR[i];\n"
    "    ctx.beginPath();for(const[a,b]of LINKS){ctx.moveTo(p[a][0],p[a][1]);ctx.lineTo(p[b][0],p[b][1]);}ctx.stroke();\n"
    "    ctx.fillStyle=COLOR[i];for(const q of p){ctx.beginPath();ctx.arc(q[0],q[1],w/200,0,7);ctx.fill();}\n"
    "    TIPS.forEach((t,f)=>{const on=s.pressed[f];ctx.beginPath();\n"
    "      ctx.arc(p[t][0],p[t][1],on?w/55:w/110,0,7);ctx.fillStyle=on?'#ff3b3b':'#fff';ctx.fill();\n"
    "      ctx.strokeStyle=COLOR[i];ctx.stroke();});\n"
    "    ctx.font='bold '+Math.round(w/30)+'px system-ui';ctx.fillStyle=COLOR[i];\n"
    "    ctx.fillText(i?'R':'L',p[0][0]-w/60,p[0][1]+w/20);\n"
    "  });\n"
    "}\n"
    "function panel(){\n"
    "  const pw=document.getElementById('power');\n"
    "  if(!state||Date.now()-lastOk>2000){pw.textContent='연결 끊김';pw.className='badge lost';return;}\n"
    "  pw.textContent=state.power?'ON':'OFF';pw.className='badge '+(state.power?'on':'off');\n"
    "  state.sides.forEach((s,i)=>{const el=document.getElementById(i?'R':'L');\n"
    "    el.querySelector('.dist').textContent=s.dist<0?'--':s.dist.toFixed(1)+'cm';\n"
    "    el.querySelector('.lv').textContent=s.level;\n"
    "    el.querySelector('.oct').textContent=s.octave;\n"
    "    el.querySelector('.led').textContent=s.led;\n"
    "    el.querySelector('.bar i').style.width=s.led+'%';\n"
    "    el.querySelector('.hz').textContent=s.freq?s.keys[s.key]+' · '+s.freq+'Hz':'';\n"
    "    el.querySelectorAll('.key').forEach((k,j)=>{const sc=s.score[j];\n"
    "      k.innerHTML='<i class=sc style=\"height:'+Math.max(0,Math.min(1,sc/(2*s.press)))*100+'%\"></i>'\n"
    "        +'<span class=sv>'+sc.toFixed(2)+'</span><span>'+s.keys[j]+'</span>';\n"
    "      k.classList.toggle('hot',sc>s.press);\n"
    "      k.classList.toggle('down',!!s.down[j]);k.classList.toggle('sound',s.freq>0&&s.key===j);});\n"
    "  });\n"
    "}\n"
    "async function pollState(){\n"
    "  try{const r=await fetch('/state?t='+Date.now());state=await r.json();lastOk=Date.now();}catch(e){}\n"
    "  panel();draw();setTimeout(pollState,60);\n"
    "}\n"
    "function pollFrame(){\n"
    "  const im=new Image();\n"
    "  im.onload=()=>{frame=im;draw();setTimeout(pollFrame,50);};\n"
    "  im.onerror=()=>setTimeout(pollFrame,500);\n"
    "  im.src='/frame.jpg?t='+Date.now();\n"
    "}\n"
    "pollState();pollFrame();\n"
    "</script></body></html>\n";

/* 소켓이 다 받을 때까지 쓴다. 브라우저가 먼저 끊으면 0. */
static int web_write_all(int fd, const void* data, size_t len) {
  const char* p = (const char*)data;
  while (len > 0) {
    ssize_t n = write(fd, p, len);
    if (n <= 0) return 0;
    p += n;
    len -= (size_t)n;
  }
  return 1;
}

static void web_send(int client, const char* status, const char* type,
                     const void* body, size_t len) {
  char head[256];
  int n = snprintf(head, sizeof(head),
                   "HTTP/1.1 %s\r\n"
                   "Content-Type: %s\r\n"
                   "Content-Length: %zu\r\n"
                   "Cache-Control: no-store\r\n"
                   "Connection: close\r\n\r\n",
                   status, type, len);
  if (web_write_all(client, head, (size_t)n)) web_write_all(client, body, len);
}

/* frame.jpg를 통째로 읽는다. 모델이 쓰는 중이면 JPEG 끝 표시(FF D9)가
 * 없으므로 잠깐 기다렸다 다시 읽는다. 성공하면 malloc한 버퍼. */
static unsigned char* web_read_frame(size_t* size) {
  for (int attempt = 0; attempt < 3; ++attempt) {
    if (attempt > 0) usleep(5000);
    FILE* f = fopen(WEB_FRAME_PATH, "rb");
    if (f == NULL) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 4) {
      fclose(f);
      continue;
    }
    unsigned char* buf = (unsigned char*)malloc((size_t)len);
    size_t got = buf != NULL ? fread(buf, 1, (size_t)len, f) : 0;
    fclose(f);
    if (got == (size_t)len && buf[0] == 0xFF && buf[1] == 0xD8 &&
        buf[len - 2] == 0xFF && buf[len - 1] == 0xD9) {
      *size = (size_t)len;
      return buf;
    }
    free(buf);
  }
  return NULL;
}

/* 연결 하나를 처음부터 끝까지 처리한다. 브라우저는 소켓을 미리 열어두고
 * 아무것도 안 보내기도 하므로 accept 스레드와 다른 스레드에서 돈다. */
static void* web_serve(void* arg) {
  const int client = (int)(intptr_t)arg;

  /* 요청 없이 붙잡고 있는 연결은 2초 뒤 놓는다 */
  struct timeval tv = {2, 0};
  setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  char request[1024];
  ssize_t n = read(client, request, sizeof(request) - 1);
  if (n <= 0) {
    close(client);
    return NULL;
  }
  request[n] = '\0';

  char method[8], path[256];
  if (sscanf(request, "%7s %255s", method, path) != 2) {
    web_send(client, "400 Bad Request", "text/plain", "bad request", 11);
    close(client);
    return NULL;
  }
  char* query = strchr(path, '?');
  if (query != NULL) *query = '\0';

  if (strcmp(path, "/") == 0) {
    web_send(client, "200 OK", "text/html; charset=utf-8", kWebPage,
             sizeof(kWebPage) - 1);
  } else if (strcmp(path, "/frame.jpg") == 0) {
    size_t size = 0;
    unsigned char* jpg = web_read_frame(&size);
    if (jpg != NULL) {
      web_send(client, "200 OK", "image/jpeg", jpg, size);
      free(jpg);
    } else {
      web_send(client, "503 Service Unavailable", "text/plain", "no frame", 8);
    }
  } else if (strcmp(path, "/state") == 0 && g_web_state != NULL) {
    char json[8192];
    size_t len = g_web_state(json, sizeof(json));
    web_send(client, "200 OK", "application/json", json, len);
  } else {
    web_send(client, "404 Not Found", "text/plain", "not found", 9);
  }
  close(client);
  return NULL;
}

/* accept()에서 계속 멈춰 있으므로 자기 스레드에서 돈다. */
static void* web_accept_loop(void* arg) {
  const int listener = (int)(intptr_t)arg;
  while (1) {
    int client = accept(listener, NULL, NULL);
    if (client < 0) continue;
    pthread_t t;
    if (pthread_create(&t, NULL, web_serve, (void*)(intptr_t)client) == 0)
      pthread_detach(t);
    else
      close(client);
  }
  return NULL;
}

/* 웹 서버를 백그라운드로 띄운다. 실패하면 0. */
static int web_start(int port, WebStateFn state_fn) {
  g_web_state = state_fn;

  const int listener = socket(AF_INET, SOCK_STREAM, 0);
  if (listener < 0) return 0;

  const int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons((uint16_t)port);

  if (bind(listener, (struct sockaddr*)&addr, sizeof(addr)) != 0 ||
      listen(listener, 16) != 0) {
    close(listener);
    return 0;
  }

  pthread_t t;
  if (pthread_create(&t, NULL, web_accept_loop, (void*)(intptr_t)listener) != 0) {
    close(listener);
    return 0;
  }
  pthread_detach(t);
  return 1;
}

#endif  // WEB_SERVER_HPP_
