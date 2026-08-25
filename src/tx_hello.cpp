// WinHTTP-under-Wine validation harness (Task 8). Reads a config, POSTs a hello line to
// the stub's /ingest, then does a short /outbox long-poll. Proves WinHTTP works under
// GE-Proton's Wine BEFORE the plugin depends on it. NOT part of the DLL.
//
// Build (on ark-host-2, MinGW):
//   x86_64-w64-mingw32-g++ -std=c++17 -O2 -Isrc -o tx_hello.exe src/tx_hello.cpp \
//     -lwinhttp -static-libgcc -static-libstdc++
// Run (inside the Proton container's Wine):
//   proton run tx_hello.exe config.json
#include <cstdio>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include "Config.h"
#include "Transport.h"

int main(int argc, char** argv) {
    std::string cfgpath = argc > 1 ? argv[1] : "config.json";
    std::ifstream f(cfgpath, std::ios::binary);
    if (!f) { printf("CONFIG-OPEN-FAIL %s\n", cfgpath.c_str()); return 2; }
    std::stringstream ss; ss << f.rdbuf();
    std::vector<std::string> bad;
    Config cfg = parse_config(ss.str(), bad);
    if (!cfg.valid) { printf("CONFIG-INVALID bad_keys=%zu\n", bad.size()); return 3; }
    printf("config ok: base_url=%s server_id=%s timeout_s=%d poll_wait_s=%d\n",
           cfg.base_url.c_str(), cfg.server_id.c_str(), cfg.timeout_s, cfg.poll_wait_s);
    fflush(stdout);

    std::string body = std::string("[{\"server_id\":\"") + cfg.server_id +
        "\",\"name\":\"tx\",\"uid\":\"0\",\"steam_id\":\"0\",\"channel\":\"Global\","
        "\"text\":\"hello from winhttp\",\"ts\":0}]";
    bool ok = tx::post_json(cfg, "/ingest", body);
    printf("POST /ingest -> %s\n", ok ? "OK" : "FAIL");
    fflush(stdout);

    std::string out = tx::get_longpoll(cfg, "/outbox?wait=1");
    printf("GET /outbox?wait=1 -> len=%zu body=%s\n", out.size(), out.c_str());
    fflush(stdout);

    return ok ? 0 : 1;
}
