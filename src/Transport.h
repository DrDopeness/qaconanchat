#pragma once
// WinHTTP transport for QAConanChat. Windows-only (Wine-implemented under Proton).
// NOT host-tested (no g++ path). Bearer + User-Agent on every request; timeouts from
// Config; NEVER throws — returns success/body, false/"" on any failure.
#include <string>
#include <cstdlib>
#include <atomic>
#include <windows.h>
#include <winhttp.h>
#include "Config.h"

namespace tx {

inline std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

struct Url { std::wstring host; INTERNET_PORT port; bool https; };

// Parse "http(s)://host[:port]" (any trailing path ignored). Handles IPv6 [..] literals and
// validates the port is 1-65535. Returns false on anything malformed (fail closed, no
// silent wrong-port default).
inline bool parse_base(const std::string& base, Url& out) {
    std::string s = base;
    out.https = false;
    if (s.rfind("https://", 0) == 0) { out.https = true; s = s.substr(8); }
    else if (s.rfind("http://", 0) == 0) { s = s.substr(7); }
    else return false;
    auto slash = s.find('/');
    if (slash != std::string::npos) s = s.substr(0, slash);
    std::string host, portstr;
    if (!s.empty() && s[0] == '[') {                       // IPv6 literal
        auto rb = s.find(']');
        if (rb == std::string::npos) return false;
        host = s.substr(1, rb - 1);
        if (rb + 1 < s.size()) { if (s[rb + 1] != ':') return false; portstr = s.substr(rb + 2); }
    } else {
        auto colon = s.find(':');
        if (colon == std::string::npos) host = s;
        else { host = s.substr(0, colon); portstr = s.substr(colon + 1); }
    }
    if (host.empty()) return false;
    INTERNET_PORT port = out.https ? 443 : 80;
    if (!portstr.empty()) {
        for (char ch : portstr) if (ch < '0' || ch > '9') return false;
        long p = std::strtol(portstr.c_str(), nullptr, 10);
        if (p < 1 || p > 65535) return false;
        port = (INTERNET_PORT)p;
    }
    out.host = widen(host);
    out.port = port;
    return true;
}

// Core request. method "POST"/"GET"; body empty for GET. On 2xx (and a complete read) sets
// resp and returns true. timeout_s bounds resolve/connect/send/receive. If `pub` is given the
// SESSION handle is published there immediately after WinHttpOpen, so another thread can
// WinHttpCloseHandle it to abort a blocked call in ANY phase (connect included). Whoever
// exchanges the handle out of `pub` owns closing it; if shutdown took it, we skip all closes
// (the handles die with the closed session; the process is exiting anyway).
inline bool request(const Config& cfg, const std::string& method, const std::string& path,
                    const std::string& body, std::string& resp, int timeout_s,
                    std::atomic<HINTERNET>* pub = nullptr) {
    resp.clear();
    HINTERNET hS = nullptr, hC = nullptr, hR = nullptr;
    bool ok = false;
    try {
        Url u;
        if (!parse_base(cfg.base_url, u)) return false;
        hS = WinHttpOpen(L"QAConanChat/1", WINHTTP_ACCESS_TYPE_NO_PROXY,
                         WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hS) return false;
        if (pub) pub->store(hS);                            // publish EARLY: abort covers connect too
        int tmo = (timeout_s > 0 ? timeout_s : 10) * 1000;
        WinHttpSetTimeouts(hS, tmo, tmo, tmo, tmo);
        hC = WinHttpConnect(hS, u.host.c_str(), u.port, 0);
        if (!hC) throw 1;
        DWORD flags = u.https ? WINHTTP_FLAG_SECURE : 0;
        hR = WinHttpOpenRequest(hC, widen(method).c_str(), widen(path).c_str(),
                                nullptr, WINHTTP_NO_REFERER,
                                WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hR) throw 1;
        // cfg.token: the `token` config key (or the legacy `bearer` fallback) -- Config
        // has already rejected control chars, so this cannot inject a header.
        std::wstring headers = L"Content-Type: application/json\r\nAuthorization: Bearer "
                               + widen(cfg.token);
        if (!WinHttpAddRequestHeaders(hR, headers.c_str(), (DWORD)-1,
                                      WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE))
            throw 1;
        BOOL sent = WinHttpSendRequest(hR, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                       (LPVOID)(body.empty() ? nullptr : body.data()),
                                       (DWORD)body.size(), (DWORD)body.size(), 0);
        if (!sent) throw 1;
        if (!WinHttpReceiveResponse(hR, nullptr)) throw 1;
        DWORD status = 0, len = sizeof(status);
        WinHttpQueryHeaders(hR, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &len, WINHTTP_NO_HEADER_INDEX);
        bool read_ok = true;
        DWORD avail = 0;
        do {
            avail = 0;
            if (!WinHttpQueryDataAvailable(hR, &avail)) { read_ok = false; break; }
            if (!avail) break;
            std::string buf(avail, 0);
            DWORD read = 0;
            if (!WinHttpReadData(hR, &buf[0], avail, &read)) { read_ok = false; break; }
            buf.resize(read);
            resp += buf;
            if (resp.size() > (1u << 20)) { read_ok = false; break; }   // 1MB cap (DoS guard)
        } while (avail > 0);
        ok = read_ok && (status >= 200 && status < 300);   // truncated read is NOT success
    } catch (...) {
        ok = false;
    }
    // Cooperative close: take the session back from `pub`. If we still own it, close all
    // three handles normally. If shutdown already exchanged+closed the session, every child
    // handle is dead with it — skip all closes (double-close would be use-after-close).
    bool own = true;
    if (pub) own = (pub->exchange(nullptr) == hS);
    if (own) {
        if (hR) WinHttpCloseHandle(hR);
        if (hC) WinHttpCloseHandle(hC);
        if (hS) WinHttpCloseHandle(hS);
    }
    return ok;
}

// POST JSON to path. Returns true on 2xx. Uses cfg.timeout_s.
inline bool post_json(const Config& cfg, const std::string& path, const std::string& body,
                      std::atomic<HINTERNET>* pub = nullptr) {
    std::string resp;
    return request(cfg, "POST", path, body, resp, cfg.timeout_s, pub);
}

// GET long-poll. Returns the response body ("" on failure). Waits up to poll_wait_s +
// timeout_s margin so the server's hold doesn't trip the client timeout.
inline std::string get_longpoll(const Config& cfg, const std::string& path,
                                std::atomic<HINTERNET>* pub = nullptr) {
    std::string resp;
    int t = (cfg.poll_wait_s > 0 ? cfg.poll_wait_s : 25) + (cfg.timeout_s > 0 ? cfg.timeout_s : 10);
    if (!request(cfg, "GET", path, "", resp, t, pub)) return std::string();
    return resp;
}

} // namespace tx
