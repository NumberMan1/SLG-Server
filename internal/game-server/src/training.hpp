#pragma once

#include <mutex>
#include <unordered_map>

#include "world.hpp"

namespace slg {

// 每个账号独享一张训练地图。训练局只驻留内存，退出后释放资源。
class TrainingRooms {
public:
    static constexpr std::string_view id = "training";
    // 名额耗尽时，已持有训练局的账号仍可继续进入。
    bool available(const std::string& account);
    nlohmann::json update(const std::string& account, const nlohmann::json& request);

private:
    using Clock = World::Clock;
    struct Session {
        World world;
        Clock::time_point expiresAt;
    };
    void expireSessions(Clock::time_point now);

    std::mutex mutex_;
    std::unordered_map<std::string, Session> sessions_;
    Clock::time_point nextExpiry_ = Clock::time_point::max();
};

}  // slg 命名空间
