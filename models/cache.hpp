#pragma once

#include <array>
#include <cstddef>
#include <mutex>

namespace am {

// 每核一个物理地址索引的直接映射 L1D。小 SMP 用总线嗅探做 MESI 状态转换。
// 这里只记录 tag/状态和流量，实际访客数据仍由 RAM 和条带锁保证一致。
class CacheModel {
public:
    static constexpr std::size_t line_bytes = 64;
    static constexpr std::size_t cpu_limit = 8;

    struct Stats {
        std::size_t hits{};
        std::size_t misses{};
        std::size_t invalidations{};
        std::size_t writebacks{};
    };

    void access(std::size_t cpu, std::size_t address, bool write) {
        const std::lock_guard lock{mutex_};
        const auto tag = address / line_bytes;
        const auto set = tag % caches_[0].size();
        auto& line = caches_.at(cpu)[set];
        const bool hit = line.state != State::invalid && line.tag == tag;
        if (hit) ++stats_.hits;
        else {
            ++stats_.misses;
            if (line.state == State::modified) ++stats_.writebacks;
            line = {tag, State::invalid};
        }

        if (hit && (!write || line.state == State::modified || line.state == State::exclusive)) {
            if (write) line.state = State::modified;
            return;
        }
        bool shared = false;
        for (std::size_t peer = 0; peer < caches_.size(); ++peer) {
            auto& copy = caches_[peer][set];
            if (peer == cpu || copy.tag != tag || copy.state == State::invalid) continue;
            shared = true;
            if (copy.state == State::modified) ++stats_.writebacks;
            if (write) {
                copy.state = State::invalid;
                ++stats_.invalidations;
            } else {
                copy.state = State::shared;
            }
        }
        line.state = write ? State::modified : shared ? State::shared : State::exclusive;
    }

    Stats stats() const {
        const std::lock_guard lock{mutex_};
        return stats_;
    }

private:
    enum class State { modified, exclusive, shared, invalid };
    struct Line {
        std::size_t tag{};
        State state = State::invalid;
    };

    std::array<std::array<Line, 32>, cpu_limit> caches_{};
    mutable std::mutex mutex_;
    Stats stats_;
};

} // namespace am
