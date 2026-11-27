// Added: a dedicated server's match feed for jediknight.zone's spectator mode,
// the network side (see jkfeed.h). Follows tristamus' browser build, which
// sends a lobby room's feed from packaging/wasm (the "Watching a match" part of
// src/Platform/Networking/WSRelay/stdComm_WSRelay.c on his web-mp), and his
// lobby's cloudflare/src/imperial-feed.js, which takes one from a server.
//
// Everything that touches the network runs on this file's own thread: the
// game's thread only puts messages in the batch (jkfeed_Copy) and keyframes in
// the queue, under a lock, and says what it wants (jkfeed_Want). Every
// JKFEED_BATCH_MS the thread makes the batch a chunk and sends at most
// JKFEED_SENDS chunks (the feed closes a socket past 20 a second).

#include "jkfeed.h"

#if defined(PLATFORM_DPLAY) && defined(PLATFORM_CURL)

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#else
#include <poll.h>
#include <pthread.h>
#include <unistd.h>
#endif

#ifdef LINUX
#include <curl/curl.h>
#else
#include "curl/curl.h"
#endif

#ifndef PLATFORM_NO_CACERT_BLOB
// Platform/Common/stdEmbeddedRes.h (not included: see jkweb_client.c)
char* stdEmbeddedRes_LoadCaBundle(void);
#endif

#define JKFEED_BATCH_MS     250
#define JKFEED_MAX_CHUNK    60000               // a chunk's bytes after its kind (the feed takes 64 KiB)
#define JKFEED_SENDS        4                   // chunks a batch tick
#define JKFEED_QUEUE_MAX    400                 // chunks waiting: past that, start again from a keyframe
#define JKFEED_KEY_MS       60000
#define JKFEED_KEY_ASK_MS   5000
#define JKFEED_KEY_MAX      (4 * 1024 * 1024)
#define JKFEED_RETRIES      6                   // socket opens before asking the lobby again
#define JKFEED_RETRY_MAX_MS 8000
#define JKFEED_ASK_MS       5000                // asking the lobby again: 5 s, doubling up to a minute
#define JKFEED_ASK_MAX_MS   60000
#define JKFEED_ASK_RESET_MS 60000               // a feed up this long starts over at JKFEED_ASK_MS
#define JKFEED_PING_MS      25000
#define JKFEED_LOG_MS       60000
#define JKFEED_HTTP_MS      8000
#define JKFEED_CONNECT_MS   5000
#define JKFEED_MAX_FRAME    (64 * 1024)

#define JKFEED_KIND_KEY      1
#define JKFEED_KIND_KEY_MORE 2
#define JKFEED_KIND_WIDE     3

typedef struct jkfeed_chunk
{
    struct jkfeed_chunk* next;
    size_t len;
    uint8_t data[];
} jkfeed_chunk;

static struct
{
    int started;
    volatile int stop;
    char site[256];
    char key[96];
    void* caBlob;

    // What the game wants (under the lock)
    int wantOn, wantOff, wantDelay;
    char wantEpisode[64], wantMap[64];

    // The feed (the thread's)
    int have, room, askedDelay, askMs, gotDelay;
    char url[512];
    uint64_t nextAskMs;
    int refused;                // 401/404: said once

    // Its socket (open is read by the game's thread)
    CURL* curl;
    curl_socket_t sock;
    volatile int open;
    int tries;
    uint64_t nextOpenMs, openAt, lastTxMs, lastBatchMs;
    uint8_t* rx;
    size_t rxLen, rxCap;
    int closeCode;

    // What goes (under the lock)
    uint8_t* batch;             // kind 3, JKFEED_MAX_CHUNK + 1
    size_t batchLen;
    jkfeed_chunk* outHead;
    jkfeed_chunk* outTail;
    int outCount;
    int keyWant;
    uint64_t keyAt, keyAskAt;

    // A keyframe being made (the game's thread, under the lock)
    int keyOn, keyKind;
    const char* keyFailed;
    jkfeed_chunk* keyHead;
    jkfeed_chunk* keyTail;
    int keyChunks;
    uint8_t* keyBuf;
    size_t keyLen, keyBytes;
    unsigned keyPackets;

    // For the log
    uint64_t statSince, statBytes;
    unsigned statPackets, statChunks, statKeys;
    char state[128];
} F;

// ---------------------------------------------------------------------------

#ifdef _WIN32
static HANDLE jkfeed_thread;
static CRITICAL_SECTION jkfeed_cs;
static void jkfeed_Lock(void) { EnterCriticalSection(&jkfeed_cs); }
static void jkfeed_Unlock(void) { LeaveCriticalSection(&jkfeed_cs); }
static void jkfeed_SleepMs(int ms) { Sleep((DWORD)ms); }
#else
static pthread_t jkfeed_thread;
static pthread_mutex_t jkfeed_mutex = PTHREAD_MUTEX_INITIALIZER;
static void jkfeed_Lock(void) { pthread_mutex_lock(&jkfeed_mutex); }
static void jkfeed_Unlock(void) { pthread_mutex_unlock(&jkfeed_mutex); }
static void jkfeed_SleepMs(int ms) { usleep((useconds_t)ms * 1000); }
#endif

static uint64_t jkfeed_NowMs(void)
{
#ifdef _WIN32
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#endif
}

// To stdout, which a dedicated server's log takes (stdLog.c). Never the key
// or a token.
static void jkfeed_Log(const char* fmt, ...)
{
    va_list ap;
    printf("feed: ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

static void jkfeed_SetState(const char* fmt, ...)
{
    char s[sizeof(F.state)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof(s), fmt, ap);
    va_end(ap);
    jkfeed_Lock();
    memcpy(F.state, s, sizeof(s));
    jkfeed_Unlock();
}

static uint32_t jkfeed_Rand(void)
{
    static uint32_t s = 0;
    if (!s) s = (uint32_t)jkfeed_NowMs() * 2654435761u ^ (uint32_t)(uintptr_t)&s;
    s ^= s << 13; s ^= s >> 17; s ^= s << 5;
    return s;
}

static void jkfeed_SetCa(CURL* c)
{
#ifndef PLATFORM_NO_CACERT_BLOB
    if (F.caBlob)
    {
        struct curl_blob blob = { F.caBlob, strlen((char*)F.caBlob), CURL_BLOB_COPY };
        curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    }
#else
    (void)c;
#endif
}

// ---------------------------------------------------------------------------
// The queue (callers hold the lock)
// ---------------------------------------------------------------------------

static jkfeed_chunk* jkfeed_NewChunk(const uint8_t* p, size_t n)
{
    jkfeed_chunk* c = (jkfeed_chunk*)malloc(sizeof(jkfeed_chunk) + n);
    if (!c) return NULL;
    c->next = NULL;
    c->len = n;
    memcpy(c->data, p, n);
    return c;
}

static void jkfeed_FreeChunks(jkfeed_chunk* c)
{
    while (c)
    {
        jkfeed_chunk* n = c->next;
        free(c);
        c = n;
    }
}

static void jkfeed_Queue(jkfeed_chunk* c)
{
    if (!c) return;
    if (F.outTail) F.outTail->next = c;
    else F.outHead = c;
    F.outTail = c;
    F.outCount++;
}

// The batch so far as a chunk in the queue.
static void jkfeed_CloseBatch(void)
{
    if (F.batchLen <= 1) return;
    jkfeed_Queue(jkfeed_NewChunk(F.batch, F.batchLen));
    F.batchLen = 0;
}

static void jkfeed_ClearQueue(void)
{
    jkfeed_FreeChunks(F.outHead);
    F.outHead = F.outTail = NULL;
    F.outCount = 0;
    F.batchLen = 0;
}

// ---------------------------------------------------------------------------
// Asking the lobby (POST <site>/imperial-feed)
// ---------------------------------------------------------------------------

typedef struct { char buf[2048]; size_t len; } jkfeed_answer;

static size_t jkfeed_Write(char* p, size_t size, size_t n, void* ctx)
{
    jkfeed_answer* a = (jkfeed_answer*)ctx;
    size_t add = size * n;
    if (a->len + add < sizeof(a->buf))
    {
        memcpy(a->buf + a->len, p, add);
        a->len += add;
        a->buf[a->len] = 0;
    }
    return size * n;
}

// The HTTP status, or 0 if the lobby couldn't be reached.
static long jkfeed_Post(const char* pBody, jkfeed_answer* pAnswer)
{
    char url[300], auth[128];
    long status = 0;
    CURL* c;
    CURLcode rc;
    struct curl_slist* pHeaders = NULL;

    snprintf(url, sizeof(url), "%s/imperial-feed", F.site);
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", F.key);
    pAnswer->len = 0;
    pAnswer->buf[0] = 0;
    c = curl_easy_init();
    if (!c) return 0;
    pHeaders = curl_slist_append(pHeaders, "Content-Type: application/json");
    pHeaders = curl_slist_append(pHeaders, auth);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, pBody);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, pHeaders);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "OpenJKDF2");
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, (long)JKFEED_HTTP_MS);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, jkfeed_Write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, pAnswer);
    jkfeed_SetCa(c);
    rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(c);
    curl_slist_free_all(pHeaders);
    if (rc != CURLE_OK)
    {
        jkfeed_Log("can't reach %s: %s", url, curl_easy_strerror(rc));
        return 0;
    }
    return status;
}

// "name": <number> in a flat JSON object; 0 if it isn't there.
static int jkfeed_JsonInt(const char* pJson, const char* pName, int* pOut)
{
    char pat[40];
    const char* p;
    snprintf(pat, sizeof(pat), "\"%s\"", pName);
    p = strstr(pJson, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    if (*p != '-' && (*p < '0' || *p > '9')) return 0;
    *pOut = atoi(p);
    return 1;
}

// "name": "<text without escapes>"; 0 if it isn't there or doesn't fit.
static int jkfeed_JsonStr(const char* pJson, const char* pName, char* pOut, size_t cap)
{
    char pat[40];
    const char* p;
    const char* e;
    snprintf(pat, sizeof(pat), "\"%s\"", pName);
    p = strstr(pJson, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    if (*p != '"') return 0;
    e = strchr(++p, '"');
    if (!e || (size_t)(e - p) >= cap || memchr(p, '\\', (size_t)(e - p))) return 0;
    memcpy(pOut, p, (size_t)(e - p));
    pOut[e - p] = 0;
    return 1;
}

static void jkfeed_AskLater(void)
{
    F.askMs = F.askMs ? F.askMs * 2 : JKFEED_ASK_MS;
    if (F.askMs > JKFEED_ASK_MAX_MS) F.askMs = JKFEED_ASK_MAX_MS;
    F.nextAskMs = jkfeed_NowMs() + (uint64_t)F.askMs;
}

static void jkfeed_CloseSocket(const char* why);

// Asks for the feed (or again, with a new delay). 1 if the lobby gave one.
static int jkfeed_Ask(const char* pEpisode, const char* pMap, int delay)
{
    char body[256], url[512];
    jkfeed_answer a;
    long status;
    int room = 0, gotDelay = 0;

    snprintf(body, sizeof(body), "{\"episode\":\"%s\",\"map\":\"%s\",\"delay\":%d}", pEpisode, pMap, delay);
    status = jkfeed_Post(body, &a);
    if (status == 401 || status == 404)
    {
        if (!F.refused)
            jkfeed_Log(status == 401 ? "%s doesn't know this server's key (spectatorKey in the server's settings)"
                                     : "%s isn't taking feeds from servers (404)", F.site);
        F.refused = 1;
        jkfeed_SetState(status == 401 ? "key refused by %s" : "not taken by %s", F.site);
        F.askMs = JKFEED_ASK_MAX_MS;
        F.nextAskMs = jkfeed_NowMs() + JKFEED_ASK_MAX_MS;
        return 0;
    }
    if (status != 200 || !jkfeed_JsonInt(a.buf, "room", &room) || !jkfeed_JsonStr(a.buf, "url", url, sizeof(url))
        || (strncmp(url, "wss://", 6) && strncmp(url, "ws://", 5)))
    {
        if (status)
            jkfeed_Log("no feed from %s (HTTP %ld)", F.site, status);
        jkfeed_SetState("asking %s again soon", F.site);
        jkfeed_AskLater();
        return 0;
    }
    jkfeed_JsonInt(a.buf, "delay", &gotDelay);
    F.refused = 0;
    if (F.have && strcmp(F.url, url))
        jkfeed_CloseSocket("the lobby gave another feed");
    if (!F.have || F.room != room)
        jkfeed_Log("watching on: room %d on %s, %d s behind", room, F.site, gotDelay);
    else if (F.gotDelay != gotDelay)
        jkfeed_Log("watching %d s behind now", gotDelay);
    F.have = 1;
    F.room = room;
    F.askedDelay = delay;
    F.gotDelay = gotDelay;
    snprintf(F.url, sizeof(F.url), "%s", url);
    F.nextAskMs = 0;
    return 1;
}

// Ends the feed: pages watching get its last delay seconds first, unless
// watching was turned off (bOff).
static void jkfeed_End(int bOff)
{
    jkfeed_answer a;
    long status;
    jkfeed_CloseSocket(bOff ? "watching off" : "match over");
    status = jkfeed_Post(bOff ? "{\"end\":true,\"off\":true}" : "{\"end\":true}", &a);
    jkfeed_Log("watching %s: room %d ended%s", bOff ? "off" : "over", F.room,
               status == 200 ? "" : " (the lobby didn't answer; it ends by itself after 10 minutes)");
    F.have = 0;
    F.room = 0;
    F.url[0] = 0;
    F.askMs = 0;
    F.nextAskMs = 0;
    jkfeed_SetState("off");
}

// ---------------------------------------------------------------------------
// The feed's WebSocket (over libcurl CONNECT_ONLY, as jkweb_client.c)
// ---------------------------------------------------------------------------

static int jkfeed_WaitSock(int forWrite, int ms)
{
#ifdef _WIN32
    fd_set s;
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    FD_ZERO(&s);
    FD_SET(F.sock, &s);
    return select(0, forWrite ? NULL : &s, forWrite ? &s : NULL, NULL, &tv) > 0;
#else
    struct pollfd p = { (int)F.sock, (short)(forWrite ? POLLOUT : POLLIN), 0 };
    return poll(&p, 1, ms) > 0;
#endif
}

static void jkfeed_CloseSocket(const char* why)
{
    if (F.curl)
    {
        if (F.open && why) jkfeed_Log("socket closed (%s)", why);
        curl_easy_cleanup(F.curl);
    }
    F.curl = NULL;
    jkfeed_Lock();
    F.open = 0;
    // What watchers miss now takes a keyframe once it's back.
    jkfeed_ClearQueue();
    F.keyWant = 1;
    jkfeed_Unlock();
    F.rxLen = 0;
}

static int jkfeed_SendRaw(const uint8_t* p, size_t n)
{
    uint64_t start = jkfeed_NowMs();
    while (n)
    {
        size_t sent = 0;
        CURLcode rc = curl_easy_send(F.curl, p, n, &sent);
        if (rc == CURLE_AGAIN)
        {
            if (jkfeed_NowMs() - start > 5000) { F.closeCode = 0; jkfeed_CloseSocket("send timeout"); return -1; }
            jkfeed_WaitSock(1, 50);
            continue;
        }
        if (rc != CURLE_OK) { F.closeCode = 0; jkfeed_CloseSocket(curl_easy_strerror(rc)); return -1; }
        p += sent;
        n -= sent;
    }
    F.lastTxMs = jkfeed_NowMs();
    return 0;
}

// A client's frames are masked (RFC 6455).
static int jkfeed_SendFrame(int opcode, const void* pData, size_t len)
{
    uint8_t hdr[14];
    uint8_t mask[4];
    uint8_t* buf;
    size_t h = 0;
    uint32_t m;
    int ret;

    if (!F.curl) return -1;
    hdr[h++] = (uint8_t)(0x80 | opcode);
    if (len < 126) hdr[h++] = (uint8_t)(0x80 | len);
    else if (len < 65536) { hdr[h++] = 0x80 | 126; hdr[h++] = (uint8_t)(len >> 8); hdr[h++] = (uint8_t)len; }
    else { hdr[h++] = 0x80 | 127; for (int i = 7; i >= 0; i--) hdr[h++] = (uint8_t)((uint64_t)len >> (8 * i)); }
    m = jkfeed_Rand();
    memcpy(mask, &m, 4);
    memcpy(hdr + h, mask, 4);
    h += 4;
    buf = (uint8_t*)malloc(h + len);
    if (!buf) return -1;
    memcpy(buf, hdr, h);
    for (size_t i = 0; i < len; i++) buf[h + i] = ((const uint8_t*)pData)[i] ^ mask[i & 3];
    ret = jkfeed_SendRaw(buf, h + len);
    free(buf);
    return ret;
}

static void jkfeed_HandleText(const char* t, size_t n)
{
    // "key": a page watching is waiting for a keyframe. A server that doesn't
    // say "files"/"say" in its ask hears nothing else.
    if (n == 3 && !memcmp(t, "key", 3))
    {
        uint64_t now = jkfeed_NowMs();
        jkfeed_Lock();
        if (now - F.keyAskAt >= JKFEED_KEY_ASK_MS)
        {
            F.keyAskAt = now;
            F.keyWant = 1;
        }
        jkfeed_Unlock();
    }
}

// Complete frames out of F.rx. Fragmented messages aren't put together: the
// feed sends short text lines only.
static void jkfeed_ParseFrames(void)
{
    size_t off = 0;
    while (F.curl)
    {
        uint8_t* p = F.rx + off;
        size_t avail = F.rxLen - off, h = 2;
        uint64_t len;
        int op, masked;
        if (avail < 2) break;
        op = p[0] & 0x0F;
        masked = p[1] & 0x80;
        len = p[1] & 0x7F;
        if (len == 126) { if (avail < 4) break; len = (uint64_t)(p[2] << 8 | p[3]); h = 4; }
        else if (len == 127) { if (avail < 10) break; len = 0; for (int i = 0; i < 8; i++) len = len << 8 | p[2 + i]; h = 10; }
        if (masked) h += 4;
        if (len > JKFEED_MAX_FRAME) { F.closeCode = 0; jkfeed_CloseSocket("frame too big"); return; }
        if (avail < h + len) break;
        if (masked)
            for (uint64_t i = 0; i < len; i++) p[h + i] ^= p[h - 4 + (i & 3)];
        if (op == 0x8)
        {
            char why[64];
            F.closeCode = len >= 2 ? (p[h] << 8 | p[h + 1]) : 1005;
            snprintf(why, sizeof(why), "closed by the feed, %d", F.closeCode);
            jkfeed_SendFrame(0x8, p + h, len >= 2 ? 2 : 0);
            jkfeed_CloseSocket(why);
            return;
        }
        if (op == 0x9) jkfeed_SendFrame(0xA, p + h, (size_t)len);
        else if (op == 0x1) jkfeed_HandleText((const char*)p + h, (size_t)len);
        off += h + len;
    }
    if (off && F.curl)
    {
        memmove(F.rx, F.rx + off, F.rxLen - off);
        F.rxLen -= off;
    }
}

// Reads what's waiting, waiting up to ms for it.
static void jkfeed_Pump(int ms)
{
    if (!F.curl) return;
    if (ms > 0) jkfeed_WaitSock(0, ms);
    for (;;)
    {
        size_t got = 0;
        CURLcode rc;
        if (F.rxCap - F.rxLen < 4096)
        {
            size_t nc = F.rxCap ? F.rxCap * 2 : 16384;
            uint8_t* nb;
            if (nc > 4 * JKFEED_MAX_FRAME) { F.closeCode = 0; jkfeed_CloseSocket("too much to read"); return; }
            nb = (uint8_t*)realloc(F.rx, nc);
            if (!nb) { F.closeCode = 0; jkfeed_CloseSocket("out of memory"); return; }
            F.rx = nb;
            F.rxCap = nc;
        }
        rc = curl_easy_recv(F.curl, F.rx + F.rxLen, F.rxCap - F.rxLen, &got);
        if (rc == CURLE_AGAIN) break;
        if (rc != CURLE_OK || got == 0)
        {
            jkfeed_ParseFrames();
            if (F.curl) { F.closeCode = 1006; jkfeed_CloseSocket(rc == CURLE_OK ? "closed" : curl_easy_strerror(rc)); }
            return;
        }
        F.rxLen += got;
        jkfeed_ParseFrames();
        if (!F.curl) return;
    }
}

// Opens F.url. 1 if it's open.
static int jkfeed_Open(void)
{
    char hostport[300], path[400], req[1024], key[25], origin[340];
    const char* u = F.url;
    const char* s;
    int tls = 1;
    uint8_t nonce[16];
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    CURLcode rc;
    uint64_t start;

    if (!strncmp(u, "wss://", 6)) u += 6;
    else if (!strncmp(u, "ws://", 5)) { u += 5; tls = 0; }
    s = strchr(u, '/');
    if (!s || s == u || (size_t)(s - u) >= sizeof(hostport)) return 0;
    memcpy(hostport, u, (size_t)(s - u));
    hostport[s - u] = 0;
    snprintf(path, sizeof(path), "%s", s);

    F.curl = curl_easy_init();
    if (!F.curl) return 0;
    snprintf(origin, sizeof(origin), "%s://%s/", tls ? "https" : "http", hostport);
    curl_easy_setopt(F.curl, CURLOPT_URL, origin);
    curl_easy_setopt(F.curl, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(F.curl, CURLOPT_CONNECTTIMEOUT_MS, (long)JKFEED_CONNECT_MS);
    curl_easy_setopt(F.curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(F.curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(F.curl, CURLOPT_NOSIGNAL, 1L);
    // Our handshake is HTTP/1.1 by hand (see jkweb_client.c: curl would offer HTTP/2)
    curl_easy_setopt(F.curl, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
    jkfeed_SetCa(F.curl);
    rc = curl_easy_perform(F.curl);
    if (rc != CURLE_OK)
    {
        jkfeed_Log("can't reach %s: %s", hostport, curl_easy_strerror(rc));
        curl_easy_cleanup(F.curl);
        F.curl = NULL;
        return 0;
    }
    curl_easy_getinfo(F.curl, CURLINFO_ACTIVESOCKET, &F.sock);
    F.rxLen = 0;

    for (int i = 0; i < 16; i += 4)
    {
        uint32_t r = jkfeed_Rand();
        memcpy(nonce + i, &r, 4);
    }
    for (int i = 0, k = 0; i < 16; i += 3)
    {
        uint32_t v = (uint32_t)nonce[i] << 16 | (i + 1 < 16 ? (uint32_t)nonce[i + 1] << 8 : 0) | (i + 2 < 16 ? nonce[i + 2] : 0);
        key[k++] = b64[(v >> 18) & 63];
        key[k++] = b64[(v >> 12) & 63];
        key[k++] = i + 1 < 16 ? b64[(v >> 6) & 63] : '=';
        key[k++] = i + 2 < 16 ? b64[v & 63] : '=';
        key[k] = 0;
    }
    snprintf(req, sizeof(req),
             "GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
             "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\nUser-Agent: OpenJKDF2\r\n\r\n",
             path, hostport, key);
    if (jkfeed_SendRaw((const uint8_t*)req, strlen(req)) < 0) return 0;

    start = jkfeed_NowMs();
    if (!F.rx)
    {
        F.rx = (uint8_t*)malloc(16384);
        F.rxCap = F.rx ? 16384 : 0;
    }
    for (;;)
    {
        char* end;
        size_t got = 0;
        if (!F.rx || F.rxLen + 1 >= F.rxCap) { F.closeCode = 0; jkfeed_CloseSocket("handshake too long"); return 0; }
        rc = curl_easy_recv(F.curl, F.rx + F.rxLen, F.rxCap - F.rxLen - 1, &got);
        if (rc == CURLE_OK && got) F.rxLen += got;
        else if (rc != CURLE_AGAIN) { F.closeCode = 0; jkfeed_CloseSocket(NULL); jkfeed_Log("handshake with %s failed", hostport); return 0; }
        F.rx[F.rxLen] = 0;
        end = strstr((char*)F.rx, "\r\n\r\n");
        if (end)
        {
            size_t hdrLen = (size_t)(end - (char*)F.rx) + 4;
            if (strncmp((char*)F.rx, "HTTP/1.1 101", 12))
            {
                char* eol = strstr((char*)F.rx, "\r\n");
                if (eol) *eol = 0;
                jkfeed_Log("%s refused the feed's socket (%s)", hostport, (char*)F.rx);
                // As a close the feed made: ask the lobby again
                F.closeCode = 4001;
                jkfeed_CloseSocket(NULL);
                return 0;
            }
            memmove(F.rx, F.rx + hdrLen, F.rxLen - hdrLen);
            F.rxLen -= hdrLen;
            break;
        }
        if (jkfeed_NowMs() - start > JKFEED_CONNECT_MS) { F.closeCode = 0; jkfeed_CloseSocket(NULL); jkfeed_Log("handshake with %s timed out", hostport); return 0; }
        jkfeed_WaitSock(0, 50);
    }

    jkfeed_Lock();
    F.open = 1;
    jkfeed_ClearQueue();
    F.keyWant = 1;
    jkfeed_Unlock();
    F.closeCode = 0;
    F.openAt = F.lastTxMs = jkfeed_NowMs();
    {
        // The address without its token
        char shown[sizeof(F.url)];
        snprintf(shown, sizeof(shown), "%s", F.url);
        if (strchr(shown, '?')) *strchr(shown, '?') = 0;
        jkfeed_Log("sending to %s", shown);
        jkfeed_SetState("on: room %d, %d s behind", F.room, F.gotDelay);
    }
    jkfeed_ParseFrames();
    return 1;
}

// The socket closed by itself: open it again soon, or, after a close the feed
// meant (or JKFEED_RETRIES tries), ask the lobby again.
static void jkfeed_AfterClose(void)
{
    int c = F.closeCode;
    if (c == 1000 || c == 1003 || c == 1008 || c == 4001 || c == 4002 || F.tries >= JKFEED_RETRIES)
    {
        if (F.openAt && jkfeed_NowMs() - F.openAt >= JKFEED_ASK_RESET_MS) F.askMs = 0;
        F.have = 0;
        F.tries = 0;
        jkfeed_AskLater();
        jkfeed_SetState("asking %s again soon", F.site);
        return;
    }
    F.tries++;
    {
        int wait = 1000 << (F.tries - 1);
        if (wait > JKFEED_RETRY_MAX_MS) wait = JKFEED_RETRY_MAX_MS;
        F.nextOpenMs = jkfeed_NowMs() + (uint64_t)wait;
    }
}

// The batch as a chunk, and the next JKFEED_SENDS chunks out.
static void jkfeed_Flush(void)
{
    jkfeed_chunk* send = NULL;
    jkfeed_chunk** pTail = &send;
    uint64_t now = jkfeed_NowMs();

    jkfeed_Lock();
    jkfeed_CloseBatch();
    for (int n = 0; n < JKFEED_SENDS && F.outHead; n++)
    {
        jkfeed_chunk* c = F.outHead;
        F.outHead = c->next;
        if (!F.outHead) F.outTail = NULL;
        F.outCount--;
        c->next = NULL;
        *pTail = c;
        pTail = &c->next;
    }
    if (F.outCount > JKFEED_QUEUE_MAX)
    {
        jkfeed_ClearQueue();
        F.keyWant = 1;
        jkfeed_Log("too far behind: starting again from a keyframe");
    }
    jkfeed_Unlock();

    for (jkfeed_chunk* c = send; c && F.curl; c = c->next)
    {
        if (jkfeed_SendFrame(0x2, c->data, c->len) < 0) break;
        F.statChunks++;
        F.statBytes += c->len;
    }
    jkfeed_FreeChunks(send);

    if (now - F.statSince >= JKFEED_LOG_MS)
    {
        double secs = (double)(now - F.statSince) / 1000.0;
        if (F.statChunks)
            jkfeed_Log("%u packets in %u chunks, %.1f KiB in %.0f s (%.2f KiB/s), %u keyframe(s)",
                       F.statPackets, F.statChunks, F.statBytes / 1024.0, secs, F.statBytes / 1024.0 / secs, F.statKeys);
        F.statPackets = F.statChunks = F.statKeys = 0;
        F.statBytes = 0;
        F.statSince = now;
    }
}

// ---------------------------------------------------------------------------
// The thread
// ---------------------------------------------------------------------------

static void jkfeed_Run(void)
{
    while (!F.stop)
    {
        int wantOn, wantOff, delay;
        char episode[64], map[64];
        uint64_t now = jkfeed_NowMs();

        jkfeed_Lock();
        wantOn = F.wantOn;
        wantOff = F.wantOff;
        delay = F.wantDelay;
        memcpy(episode, F.wantEpisode, sizeof(episode));
        memcpy(map, F.wantMap, sizeof(map));
        jkfeed_Unlock();

        if (!wantOn)
        {
            if (F.have) jkfeed_End(wantOff);
            F.refused = 0;
        }
        else if ((!F.have && now >= F.nextAskMs) || (F.have && delay != F.askedDelay && now >= F.nextAskMs))
        {
            jkfeed_SetState("asking %s", F.site);
            if (!jkfeed_Ask(episode, map, delay) && F.have)
                F.askedDelay = delay;   // keep the feed with its old delay; don't ask in a loop
        }

        if (F.have && !F.curl && now >= F.nextOpenMs)
        {
            if (!jkfeed_Open())
                jkfeed_AfterClose();
            else
                F.tries = 0;
        }

        if (F.curl)
        {
            int wait = (int)(F.lastBatchMs + JKFEED_BATCH_MS - jkfeed_NowMs());
            if (wait > JKFEED_BATCH_MS) wait = JKFEED_BATCH_MS;
            jkfeed_Pump(wait > 0 ? wait : 0);
            if (!F.curl) { jkfeed_AfterClose(); continue; }
            if (jkfeed_NowMs() - F.lastBatchMs >= JKFEED_BATCH_MS)
            {
                F.lastBatchMs = jkfeed_NowMs();
                jkfeed_Flush();
                if (!F.curl) { jkfeed_AfterClose(); continue; }
            }
            if (jkfeed_NowMs() - F.lastTxMs > JKFEED_PING_MS)
                jkfeed_SendFrame(0x9, "", 0);
        }
        else
            jkfeed_SleepMs(50);
    }
    if (F.have) jkfeed_End(0);
    jkfeed_CloseSocket(NULL);
}

#ifdef _WIN32
static DWORD WINAPI jkfeed_Thread(LPVOID arg) { (void)arg; jkfeed_Run(); return 0; }
#else
static void* jkfeed_Thread(void* arg) { (void)arg; jkfeed_Run(); return NULL; }
#endif

// ---------------------------------------------------------------------------
// The game's side
// ---------------------------------------------------------------------------

int jkfeed_Start(const char* pSite, const char* pKey)
{
    size_t n;
    if (F.started) return 1;
    if (!pSite || !pSite[0] || !pKey || strlen(pKey) < 32 || strlen(pKey) >= sizeof(F.key)
        || strspn(pKey, "0123456789abcdef") != strlen(pKey))
    {
        jkfeed_Log("spectatorKey isn't a key (32 to 64 hex digits): no feed");
        return 0;
    }
    snprintf(F.site, sizeof(F.site), "%s", pSite);
    n = strlen(F.site);
    while (n && F.site[n - 1] == '/') F.site[--n] = 0;
    if (strncmp(F.site, "https://", 8) && strncmp(F.site, "http://", 7))
    {
        char s[sizeof(F.site)];
        snprintf(s, sizeof(s), "https://%s", F.site);
        memcpy(F.site, s, sizeof(s));
    }
    snprintf(F.key, sizeof(F.key), "%s", pKey);
    F.batch = (uint8_t*)malloc(JKFEED_MAX_CHUNK + 1);
    if (!F.batch) return 0;
    curl_global_init(CURL_GLOBAL_DEFAULT);
#ifndef PLATFORM_NO_CACERT_BLOB
    F.caBlob = stdEmbeddedRes_LoadCaBundle();
#endif
    F.statSince = jkfeed_NowMs();
    snprintf(F.state, sizeof(F.state), "off");
#ifdef _WIN32
    InitializeCriticalSection(&jkfeed_cs);
    jkfeed_thread = CreateThread(NULL, 0, jkfeed_Thread, NULL, 0, NULL);
    if (!jkfeed_thread) return 0;
#else
    if (pthread_create(&jkfeed_thread, NULL, jkfeed_Thread, NULL) != 0) return 0;
#endif
    F.started = 1;
    jkfeed_Log("sending matches to %s while players are on", F.site);
    return 1;
}

void jkfeed_Stop(void)
{
    if (!F.started) return;
    jkfeed_Lock();
    F.wantOn = 0;
    jkfeed_Unlock();
    F.stop = 1;
#ifdef _WIN32
    WaitForSingleObject(jkfeed_thread, 5000);
    CloseHandle(jkfeed_thread);
#else
    pthread_join(jkfeed_thread, NULL);
#endif
    F.started = 0;
}

void jkfeed_Want(int bOn, const char* pEpisode, const char* pMap, int delaySecs, int bOff)
{
    if (!F.started) return;
    jkfeed_Lock();
    F.wantOn = bOn;
    F.wantOff = bOn ? 0 : bOff;
    if (bOn)
    {
        snprintf(F.wantEpisode, sizeof(F.wantEpisode), "%s", pEpisode ? pEpisode : "");
        snprintf(F.wantMap, sizeof(F.wantMap), "%s", pMap ? pMap : "");
        F.wantDelay = delaySecs;
    }
    jkfeed_Unlock();
}

int jkfeed_IsOpen(void)
{
    return F.started && F.open;
}

void jkfeed_Copy(uint32_t idFrom, const void* pData, size_t len)
{
    uint8_t* p;
    if (!F.started || !F.open || len > 0xFFFF) return;
    jkfeed_Lock();
    if (F.open)
    {
        if (F.batchLen + 6 + len > JKFEED_MAX_CHUNK + 1)
            jkfeed_CloseBatch();
        if (!F.batchLen)
        {
            F.batch[0] = JKFEED_KIND_WIDE;
            F.batchLen = 1;
        }
        p = F.batch + F.batchLen;
        p[0] = (uint8_t)idFrom; p[1] = (uint8_t)(idFrom >> 8); p[2] = (uint8_t)(idFrom >> 16); p[3] = (uint8_t)(idFrom >> 24);
        p[4] = (uint8_t)len; p[5] = (uint8_t)(len >> 8);
        memcpy(p + 6, pData, len);
        F.batchLen += 6 + len;
        F.statPackets++;
    }
    jkfeed_Unlock();
}

int jkfeed_KeyWanted(int bNewLevel)
{
    int ret = 0;
    uint64_t now = jkfeed_NowMs();
    if (!F.started || !F.open) return 0;
    jkfeed_Lock();
    if (F.open && !F.keyOn && F.outCount <= 8
        && (bNewLevel || F.keyWant || now - F.keyAt >= JKFEED_KEY_MS))
    {
        F.keyWant = 0;
        F.keyAt = now;
        ret = 1;
    }
    jkfeed_Unlock();
    return ret;
}

// One record of the keyframe (caller holds the lock).
static void jkfeed_KeyRecord(const void* pData, size_t len)
{
    if (!F.keyOn || F.keyFailed) return;
    if (len > 0xFFFF) { F.keyFailed = "a message too big"; return; }
    if (F.keyLen + 2 + len > JKFEED_MAX_CHUNK + 1)
    {
        jkfeed_chunk* c = jkfeed_NewChunk(F.keyBuf, F.keyLen);
        if (!c) { F.keyFailed = "out of memory"; return; }
        if (F.keyTail) F.keyTail->next = c;
        else F.keyHead = c;
        F.keyTail = c;
        F.keyChunks++;
        F.keyKind = JKFEED_KIND_KEY_MORE;
        F.keyBuf[0] = (uint8_t)F.keyKind;
        F.keyLen = 1;
    }
    F.keyBuf[F.keyLen] = (uint8_t)len;
    F.keyBuf[F.keyLen + 1] = (uint8_t)(len >> 8);
    memcpy(F.keyBuf + F.keyLen + 2, pData, len);
    F.keyLen += 2 + len;
    F.keyBytes += 2 + len;
    F.keyPackets++;
    if (F.keyBytes > JKFEED_KEY_MAX) F.keyFailed = "over 4 MiB";
}

void jkfeed_KeyBegin(const char* pHeadJson)
{
    char head[1024];
    if (!F.started) return;
    snprintf(head, sizeof(head), "JKF1%s", pHeadJson);
    jkfeed_Lock();
    if (!F.keyBuf) F.keyBuf = (uint8_t*)malloc(JKFEED_MAX_CHUNK + 1);
    if (F.keyBuf && F.open)
    {
        // What came before goes first
        jkfeed_CloseBatch();
        F.keyOn = 1;
        F.keyFailed = NULL;
        F.keyHead = F.keyTail = NULL;
        F.keyChunks = 0;
        F.keyKind = JKFEED_KIND_KEY;
        F.keyBuf[0] = (uint8_t)F.keyKind;
        F.keyLen = 1;
        F.keyBytes = 0;
        F.keyPackets = 0;
        jkfeed_KeyRecord(head, strlen(head));
    }
    jkfeed_Unlock();
}

void jkfeed_KeyAdd(const void* pData, size_t len)
{
    if (!F.started) return;
    jkfeed_Lock();
    jkfeed_KeyRecord(pData, len);
    jkfeed_Unlock();
}

void jkfeed_KeyEnd(void)
{
    static const char end[] = "JKF1{\"v\":1,\"end\":true}";
    if (!F.started) return;
    jkfeed_Lock();
    if (F.keyOn)
    {
        jkfeed_KeyRecord(end, sizeof(end) - 1);
        if (!F.keyFailed && F.keyLen > 1)
        {
            jkfeed_chunk* c = jkfeed_NewChunk(F.keyBuf, F.keyLen);
            if (!c) F.keyFailed = "out of memory";
            else
            {
                if (F.keyTail) F.keyTail->next = c;
                else F.keyHead = c;
                F.keyTail = c;
                F.keyChunks++;
            }
        }
        if (F.keyFailed || !F.open)
        {
            if (F.keyFailed) jkfeed_Log("keyframe not sent: %s", F.keyFailed);
            jkfeed_FreeChunks(F.keyHead);
        }
        else
        {
            // The keyframe's chunks in the queue, in order
            for (jkfeed_chunk* c = F.keyHead; c; )
            {
                jkfeed_chunk* n = c->next;
                c->next = NULL;
                jkfeed_Queue(c);
                c = n;
            }
            F.statKeys++;
        }
        F.keyHead = F.keyTail = NULL;
        F.keyOn = 0;
    }
    jkfeed_Unlock();
}

void jkfeed_Describe(char* pOut, size_t cap)
{
    if (!F.started)
    {
        snprintf(pOut, cap, "not sending (no spectatorKey)");
        return;
    }
    jkfeed_Lock();
    snprintf(pOut, cap, "%s (%s)", F.state, F.site);
    jkfeed_Unlock();
}

#endif
