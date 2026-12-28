#define _CRT_SECURE_NO_WARNINGS
#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>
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

static double straight_km(double a, double b, double c, double d) {
    double r = 3.14159265358979 / 180;
    double h = pow(sin((c - a) * r / 2), 2) + cos(a * r) * cos(c * r) * pow(sin((d - b) * r / 2), 2);
    return 12742 * asin(sqrt(h));
}

static void route(SOCKET s, const char *query) {
    const char *names[4] = {"slat", "slon", "elat", "elon"};
    double v[4]; char t[40], mode[16], path[900];
    for (int i = 0; i < 4; i++) {
        if (!param(query, names[i], t, sizeof t)) { fail(s, "Choose both places from the list."); return; }
        v[i] = atof(t);
    }
    if (!param(query, "mode", mode, sizeof mode)) strcpy(mode, "car");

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
        forward(s, "api.tomtom.com", path);
    } else {
        sprintf(path, "/routed-%s/route/v1/driving/%.6f,%.6f;%.6f,%.6f?alternatives=true&overview=full&geometries=geojson",
                !strcmp(mode, "walk") ? "foot" : "car", v[1], v[0], v[3], v[2]);
        forward(s, "routing.openstreetmap.de", path);
    }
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

static DWORD WINAPI handle(LPVOID arg) {
    SOCKET s = (SOCKET)arg;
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
        else fail(s, "Not found.");
    }
    closesocket(s);
    return 0;
}

int main(void) {
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    KEY = getenv("TOMTOM_KEY");
    if (KEY && (!*KEY || strlen(KEY) > 100)) KEY = NULL;
    SOCKET srv = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(5000);
    a.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (bind(srv, (struct sockaddr *)&a, sizeof a) || listen(srv, 16)) {
        puts("Port 5000 is busy. Close the other app and try again.");
        return 1;
    }
    puts("Running on http://127.0.0.1:5000  (Ctrl+C to stop)");
    fflush(stdout);
    for (;;) {
        SOCKET c = accept(srv, NULL, NULL);
        if (c == INVALID_SOCKET) continue;
        DWORD ms = 10000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (char *)&ms, sizeof ms);
        HANDLE th = CreateThread(NULL, 0, handle, (LPVOID)c, 0, NULL);
        if (th) CloseHandle(th); else closesocket(c);
    }
}
