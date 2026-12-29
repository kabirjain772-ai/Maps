#define _CRT_SECURE_NO_WARNINGS
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>
#else
#include <arpa/inet.h>
#include <curl/curl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
typedef int SOCKET;
#define INVALID_SOCKET (-1)
#define closesocket close
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winhttp.lib")

static const char *KEY; /* TOMTOM_KEY, optional */

static void send_all(SOCKET s, const char *p, int n) {
    while (n > 0) { int k = send(s, p, n, 0); if (k <= 0) return; p += k; n -= k; }
}
static void reply(SOCKET s, const char *type, const char *body, int len) {
    char h[200];
    int n = sprintf(h, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %d\r\nConnection: close\r\n\r\n", type, len);
    send_all(s, h, n);
    send_all(s, body, len);
}
static void json(SOCKET s, const char *body) { reply(s, "application/json", body, (int)strlen(body)); }
static void fail(SOCKET s, const char *msg) {
    char b[200]; sprintf(b, "{\"error\":\"%s\"}", msg); json(s, b);
}

#ifdef _WIN32
/* HTTPS GET; returns a malloc'd body, or NULL on failure */
static char *fetch(const char *host, const char *path, int *len) {
    wchar_t whost[200], wpath[2000];
    MultiByteToWideChar(CP_UTF8, 0, host, -1, whost, 200);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 2000);
    char *buf = NULL; DWORD got, status = 0, sz = sizeof status; int total = 0, ok = 0;
    HINTERNET ses = WinHttpOpen(L"route-planner-student-project", 0, NULL, NULL, 0), con = NULL, req = NULL;
    if (ses) con = WinHttpConnect(ses, whost, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (con) req = WinHttpOpenRequest(con, L"GET", wpath, NULL, NULL, NULL, WINHTTP_FLAG_SECURE);
    if (req && WinHttpSendRequest(req, NULL, 0, NULL, 0, 0, 0) && WinHttpReceiveResponse(req, NULL)) {
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &status, &sz, NULL);
        while (status == 200) {
            char *bigger = realloc(buf, total + 8192);
            if (!bigger) break;
            buf = bigger;
            if (!WinHttpReadData(req, buf + total, 8192, &got)) break;
            if (!got) { ok = 1; break; }
            total += got;
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
    if (!ok) { free(buf); return NULL; }
    *len = total;
    return buf;
}
#else
typedef struct { char *p; int n; } Buf;
static size_t collect(char *data, size_t size, size_t count, void *arg) {
    Buf *b = arg; size_t k = size * count;
    char *bigger = realloc(b->p, b->n + k + 1);
    if (!bigger) return 0;
    b->p = bigger; memcpy(b->p + b->n, data, k); b->n += (int)k;
    return k;
}
static char *fetch(const char *host, const char *path, int *len) {
    char url[2200]; long status = 0; Buf b = {0};
    snprintf(url, sizeof url, "https://%s%s", host, path);
    CURL *c = curl_easy_init();
    if (!c) return NULL;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "route-planner-student-project");
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    CURLcode r = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(c);
    if (r != CURLE_OK || status != 200) { free(b.p); return NULL; }
    *len = b.n;
    return b.p;
}
#endif
static void forward(SOCKET s, const char *host, const char *path) {
    int len; char *body = fetch(host, path, &len);
    if (!body) { fail(s, "Map service is unavailable. Try again."); return; }
    reply(s, "application/json", body, len);
    free(body);
}

/* copies the value of name=... from the query string */
static int param(const char *query, const char *name, char *out, int max) {
    size_t n = strlen(name); const char *p = query;
    while (p && *p) {
        if (!strncmp(p, name, n) && p[n] == '=') {
            int i = 0;
            for (p += n + 1; *p && *p != '&' && i < max - 1; p++) out[i++] = *p;
            out[i] = 0;
            return i > 0;
        }
        p = strchr(p, '&'); if (p) p++;
    }
    return 0;
}

static void suggest(SOCKET s, const char *query) {
    char q[600], path[900];
    if (!param(query, "q", q, sizeof q)) { json(s, "{}"); return; }
    /* only URL-encoded text is allowed through */
    if (strspn(q, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789%-_.~*'()!+") != strlen(q)) {
        fail(s, "Invalid search."); return;
    }
    if (KEY) {
        sprintf(path, "/search/2/search/%s.json?key=%s&typeahead=true&limit=6", q, KEY);
        forward(s, "api.tomtom.com", path);
    } else {
        sprintf(path, "/api/?q=%s&limit=6", q);
        forward(s, "photon.komoot.io", path);
    }
}

/* places of one kind around a point, up to 20 km away */
static void nearby(SOCKET s, const char *query) {
    char q[200], fuel[8] = "", lat[40], lon[40], path[700];
    if (!KEY) { fail(s, "Nearby search needs the TomTom key."); return; }
    if (!param(query, "q", q, sizeof q) || !param(query, "lat", lat, sizeof lat) || !param(query, "lon", lon, sizeof lon)) {
        fail(s, "Set your location first."); return;
    }
    if (strspn(q, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789%-_.~*'()!") != strlen(q)) {
        fail(s, "Invalid search."); return;
    }
    param(query, "fuel", fuel, sizeof fuel);
    char set[12];
    if (param(query, "set", set, sizeof set)) { /* text search inside one category */
        sprintf(path, "/search/2/search/%s.json?key=%s&lat=%.6f&lon=%.6f&radius=20000&limit=50&categorySet=%d",
                q, KEY, atof(lat), atof(lon), atoi(set));
        forward(s, "api.tomtom.com", path);
        return;
    }
    sprintf(path, "/search/2/categorySearch/%s.json?key=%s&lat=%.6f&lon=%.6f&radius=20000&limit=50%s",
            q, KEY, atof(lat), atof(lon), !strcmp(fuel, "CNG") ? "&fuelSet=CNG" : "");
    forward(s, "api.tomtom.com", path);
}

static double straight_km(double a, double b, double c, double d) {
    double r = 3.14159265358979 / 180;
    double h = pow(sin((c - a) * r / 2), 2) + cos(a * r) * cos(c * r) * pow(sin((d - b) * r / 2), 2);
    return 12742 * asin(sqrt(h));
}

static void route(SOCKET s, const char *query) {
    const char *names[4] = {"slat", "slon", "elat", "elon"};
    double v[4]; char t[40], mode[16], type[8] = "", path[900];
    for (int i = 0; i < 4; i++) {
        if (!param(query, names[i], t, sizeof t)) { fail(s, "Choose both places from the list."); return; }
        v[i] = atof(t);
    }
    if (!param(query, "mode", mode, sizeof mode)) strcpy(mode, "car");
    param(query, "type", type, sizeof type);

    if (!strcmp(mode, "train") || !strcmp(mode, "flight")) {
        int flight = mode[0] == 'f';
        double d = straight_km(v[0], v[1], v[2], v[3]);
        if (flight && d < 150) { fail(s, "Too close for a flight to make sense."); return; }
        double km = flight ? d : d * 1.25;
        double min = flight ? km / 750 * 60 + 180 : km / 55 * 60 + 45;
        sprintf(path, "{\"estimate\":{\"km\":%.2f,\"min\":%.1f}}", km, min);
        json(s, path);
        return;
    }
    if (KEY) {
        const char *tt = !strcmp(mode, "bus") ? "bus" : !strcmp(mode, "bike") ? "motorcycle"
                       : !strcmp(mode, "walk") ? "pedestrian" : "car";
        sprintf(path, "/routing/1/calculateRoute/%.6f,%.6f:%.6f,%.6f/json?key=%s&traffic=true&travelMode=%s&sectionType=traffic&maxAlternatives=2",
                v[0], v[1], v[2], v[3], KEY, tt);
        if (!strcmp(type, "short")) strcat(path, "&routeType=shortest");
        forward(s, "api.tomtom.com", path);
    } else {
        sprintf(path, "/routed-%s/route/v1/driving/%.6f,%.6f;%.6f,%.6f?alternatives=true&overview=full&geometries=geojson",
                !strcmp(mode, "walk") ? "foot" : "car", v[1], v[0], v[3], v[2]);
        forward(s, "routing.openstreetmap.de", path);
    }
}

/* traffic map tiles, fetched here so the key never reaches the browser */
static void traffic(SOCKET s, const char *query) {
    char z[8], x[12], y[12], path[300];
    if (!KEY || !param(query, "z", z, sizeof z) || !param(query, "x", x, sizeof x) || !param(query, "y", y, sizeof y)) {
        fail(s, "Traffic is off."); return;
    }
    sprintf(path, "/traffic/map/4/tile/flow/relative-delay/%d/%d/%d.png?key=%s", atoi(z), atoi(x), atoi(y), KEY);
    int len; char *body = fetch("api.tomtom.com", path, &len);
    if (!body) { fail(s, "Traffic is unavailable."); return; }
    reply(s, "image/png", body, len);
    free(body);
}

static void page(SOCKET s) {
    FILE *f = fopen("index.html", "rb");
    if (!f) { fail(s, "index.html not found. Run from the project folder."); return; }
    static const int MAX = 100000;
    char *b = malloc(MAX);
    int n = b ? (int)fread(b, 1, MAX, f) : 0;
    fclose(f);
    reply(s, "text/html; charset=utf-8", b, n);
    free(b);
}

static void handle(SOCKET s) {
    char req[8192]; int n = 0, k;
    while (n < (int)sizeof req - 1 && (k = recv(s, req + n, sizeof req - 1 - n, 0)) > 0) {
        n += k; req[n] = 0;
        if (strstr(req, "\r\n\r\n")) break;
    }
    req[n] = 0;
    char url[2000];
    if (sscanf(req, "GET %1999s", url) == 1) {
        char *query = strchr(url, '?');
        if (query) *query++ = 0; else query = "";
        if (!strcmp(url, "/")) page(s);
        else if (!strcmp(url, "/api/config")) json(s, KEY ? "{\"tomtom\":true}" : "{\"tomtom\":false}");
        else if (!strcmp(url, "/api/suggest")) suggest(s, query);
        else if (!strcmp(url, "/api/route")) route(s, query);
        else if (!strcmp(url, "/api/nearby")) nearby(s, query);
        else if (!strcmp(url, "/api/traffic")) traffic(s, query);
        else fail(s, "Not found.");
    }
    closesocket(s);
}
#ifdef _WIN32
static DWORD WINAPI worker(LPVOID arg) { handle((SOCKET)arg); return 0; }
#else
static void *worker(void *arg) { handle((SOCKET)(long)arg); return NULL; }
#endif

int main(void) {
#ifdef _WIN32
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
#else
    signal(SIGPIPE, SIG_IGN);
    curl_global_init(CURL_GLOBAL_DEFAULT);
#endif
    KEY = getenv("TOMTOM_KEY");
    if (KEY && (!*KEY || strlen(KEY) > 100)) KEY = NULL;
    const char *env = getenv("PORT"); /* set by hosts such as Railway */
    int port = env ? atoi(env) : 5000;
    SOCKET srv = socket(AF_INET, SOCK_STREAM, 0);
#ifndef _WIN32
    int yes = 1; setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
#endif
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = inet_addr(env ? "0.0.0.0" : "127.0.0.1");
    if (bind(srv, (struct sockaddr *)&a, sizeof a) || listen(srv, 16)) {
        puts("The port is busy. Close the other app and try again.");
        return 1;
    }
    printf("Running on http://127.0.0.1:%d  (Ctrl+C to stop)\n", port);
    fflush(stdout);
    for (;;) {
        SOCKET c = accept(srv, NULL, NULL);
        if (c == INVALID_SOCKET) continue;
#ifdef _WIN32
        DWORD ms = 10000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (char *)&ms, sizeof ms);
        HANDLE th = CreateThread(NULL, 0, worker, (LPVOID)c, 0, NULL);
        if (th) CloseHandle(th); else closesocket(c);
#else
        struct timeval tv = {10, 0};
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        pthread_t th;
        if (pthread_create(&th, NULL, worker, (void *)(long)c)) close(c); else pthread_detach(th);
#endif
    }
}
