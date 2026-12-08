#include "cache.hpp"

#include <array>
#include <compare>
#include <cstddef>
#include <iostream>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace {

enum class Model { sc, fifo_buffer, per_address_buffer };
enum class Kind { store, load, fence, release, acquire };
struct Op { Kind kind; std::size_t address = 0; int value = 0; std::size_t result = 0; };
using Program = std::array<std::vector<Op>, 2>;
using Outcome = std::pair<int, int>;

struct Write {
    std::size_t address;
    int value;
    auto operator<=>(const Write&) const = default;
};

struct Cpu {
    std::size_t pc = 0;
    std::array<int, 2> registers{};
    std::vector<Write> pending;
    auto operator<=>(const Cpu&) const = default;
};

struct State {
    std::array<int, 2> memory{};
    std::array<Cpu, 2> cpus;
    auto operator<=>(const State&) const = default;
};

int load(const State& state, std::size_t cpu, std::size_t address) {
    const auto& pending = state.cpus[cpu].pending;
    // Store forwarding：本核先看自己的最新待写值，再看其他核可见的值。
    for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
        if (it->address == address) return it->value;
    }
    return state.memory[address];
}

void explore(const Program& program, Model model, const State& state, bool message,
             std::set<State>& seen, std::set<Outcome>& outcomes) {
    if (!seen.insert(state).second) return;
    if (state.cpus[0].pc == program[0].size() && state.cpus[1].pc == program[1].size()) {
        const auto& first = state.cpus[0].registers;
        const auto& second = state.cpus[1].registers;
        outcomes.emplace(message ? second[1] : first[0], second[0]);
        return;
    }

    for (std::size_t index = 0; index < state.cpus.size(); ++index) {
        const auto& current = state.cpus[index];
        if (current.pc < program[index].size()) {
            const auto op = program[index][current.pc];
            if ((op.kind != Kind::fence && op.kind != Kind::release) || current.pending.empty()) {
                auto next = state;
                auto& cpu = next.cpus[index];
                ++cpu.pc;
                switch (op.kind) {
                case Kind::store:
                    if (model == Model::sc) next.memory[op.address] = op.value;
                    else cpu.pending.push_back({op.address, op.value});
                    break;
                case Kind::release: next.memory[op.address] = op.value; break;
                case Kind::load: case Kind::acquire:
                    // 这个模型本就顺序发射 load。acquire 后的 load 不能跑到它前面。
                    cpu.registers[op.result] = load(state, index, op.address);
                    break;
                case Kind::fence: break;
                }
                explore(program, model, next, message, seen, outcomes);
            }
        }

        std::array<bool, 2> visited{};
        for (std::size_t i = 0; i < current.pending.size(); ++i) {
            const auto write = current.pending[i];
            if (visited[write.address]) continue;
            visited[write.address] = true;
            auto next = state;
            auto& pending = next.cpus[index].pending;
            pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(i));
            next.memory[write.address] = write.value;
            explore(program, model, next, message, seen, outcomes);
            if (model == Model::fifo_buffer) break;
        }
    }
}

std::set<Outcome> report(std::string_view title, const Program& program, Model model, bool message = false) {
    std::set<State> seen;
    std::set<Outcome> outcomes;
    explore(program, model, State{}, message, seen, outcomes);
    std::cout << title;
    for (const auto& [a, b] : outcomes) std::cout << " (" << a << ',' << b << ')';
    std::cout << '\n';
    return outcomes;
}

std::size_t invalidations(std::size_t second) {
    am::CacheModel caches;
    for (unsigned i = 0; i < 100; ++i) {
        caches.access(0, 0, true);
        caches.access(1, second, true);
    }
    const auto stats = caches.stats();
    std::cout << "MESI second-address=" << second << " invalidations=" << stats.invalidations
              << " hits=" << stats.hits << " misses=" << stats.misses << '\n';
    return stats.invalidations;
}

} // namespace

int main() {
    const Program buffering{{{{Kind::store, 0, 1}, {Kind::load, 1}},
                             {{Kind::store, 1, 1}, {Kind::load, 0}}}};
    auto fenced = buffering;
    for (auto& ops : fenced) ops.insert(ops.begin() + 1, {Kind::fence});
    const auto sc = report("Store Buffering / SC", buffering, Model::sc);
    const auto tso = report("Store Buffering / FIFO", buffering, Model::fifo_buffer);
    const auto fence = report("Store Buffering / FIFO + fence", fenced, Model::fifo_buffer);

    const Program message{{{{Kind::store, 0, 10}, {Kind::store, 1, 20}},
                           {{Kind::load, 1}, {Kind::load, 0, 0, 1}}}};
    auto synchronized = message;
    synchronized[0][1].kind = Kind::release;
    synchronized[1][0].kind = Kind::acquire;
    const auto weak = report("Message Passing / per-address buffers (X,Y)", message,
                             Model::per_address_buffer, true);
    const auto acquire_release = report("Message Passing / release-acquire (X,Y)", synchronized,
                                        Model::per_address_buffer, true);
    const auto same_line = invalidations(4);
    const auto split_lines = invalidations(am::CacheModel::line_bytes);
    return sc.contains({0, 0}) || !tso.contains({0, 0}) || fence.contains({0, 0}) ||
           !weak.contains({0, 20}) || acquire_release.contains({0, 20}) ||
           same_line == 0 || split_lines != 0;
}
