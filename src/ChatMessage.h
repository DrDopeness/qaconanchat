#pragma once
#include <string>
#include <vector>
#include "json.hpp"

struct ChatMessage {
    std::string server_id, name, uid, steam_id, channel, text;
    long long ts = 0;
};

inline std::string chat_batch_json(const std::vector<ChatMessage>& msgs) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : msgs)
        arr.push_back({{"server_id",m.server_id},{"ts",m.ts},{"name",m.name},
                       {"uid",m.uid},{"steam_id",m.steam_id},{"channel",m.channel},{"text",m.text}});
    // error_handler_t::replace: arbitrary chat bytes -> U+FFFD instead of throwing
    return arr.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}
