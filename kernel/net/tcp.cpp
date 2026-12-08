#include "tcp.hpp"
#include "am/am.hpp"
#include "kernel/task/scheduler.hpp"

namespace net::tcp {
namespace {
constexpr Byte fin = 1, syn = 2, rst = 4, psh = 8, ack = 16;
constexpr unsigned payload_limit = 512, first_rto = 8;
enum class State { closed, syn_received, connected, failed };
struct Pending {
    uint32_t seq;
    Byte flags, data[payload_limit];
    unsigned length, age, rto, retries;
    uint32_t end() const { return seq + length + bool(flags & (syn | fin)); }
};
struct Connection {
    State state;
    Peer peer;
    uint16_t port, peer_window, mss;
    uint32_t receive_next, send_next, window_seq, window_ack;
    bool owned, closing, receive_eof, fin_acked;
    Byte buffer[2048];
    unsigned begin, used, close_age;
    Pending pending;
} c;
// 只有一个已建立连接。前一个连接还在收尾时，记住下一次被动打开的 SYN，
// 避免连续短 HTTP 请求必须等对端的重传计时器才能开始握手。
struct OpenRequest { Peer peer; uint16_t port, window, mss; uint32_t seq; };
OpenRequest waiting{};
bool drop_once;
bool occupied() { return c.state != State::closed; }
uint32_t initial_seq = 1000;
bool before(uint32_t a, uint32_t b) { return static_cast<int32_t>(a - b) < 0; }
void wake() { kernel::wake_channel(&stream); kernel::wake_channel(&listener); }

void emit(uint32_t seq, Byte flags, const Byte* payload = nullptr, unsigned n = 0) {
    Byte segment[24 + payload_limit]{};
    put16(segment, c.port);
    put16(segment + 2, c.peer.port);
    put32(segment + 4, seq);
    put32(segment + 8, c.receive_next);
    unsigned header = 20;
    if (flags & syn) {
        // 向对端公布可接收的 MSS；自己发送时也遵守对端的选项。
        segment[20] = 2; segment[21] = 4;
        put16(segment + 22, payload_limit);
        header = 24;
    }
    segment[12] = (header / 4) << 4;
    segment[13] = flags;
    put16(segment + 14, sizeof(c.buffer) - c.used);
    if (n) __builtin_memcpy(segment + header, payload, n);
    ip_send(c.peer, 6, segment, header + n);
}
void transmit() { auto& p = c.pending; emit(p.seq, p.flags, p.data, p.length); }
void queue(Byte flags, const Byte* data = nullptr, unsigned length = 0) {
    auto& p = c.pending;
    p.seq = c.send_next;
    p.flags = flags;
    p.length = length;
    if (length) __builtin_memcpy(p.data, data, length);
    p.retries = p.age = 0;
    p.rto = first_rto;
    c.send_next = p.end(); // SYN 和 FIN 各占一个序号；重发沿用 p.seq。
    if (length && drop_once) {
        drop_once = false;
        am::print("net test: withheld first TCP data transmission\n");
    } else transmit();
}
void fail() {
    c.state = c.owned ? State::failed : State::closed;
    c.pending.flags = 0;
    wake();
}
void advance_close() {
    if (!c.closing || c.pending.flags || c.state != State::connected) return;
    if (!c.fin_acked) queue(fin | ack);
    else if (c.receive_eof) c.state = State::closed;
}
uint16_t peer_mss(const Byte* data, unsigned header) {
    for (unsigned i = 20; i < header;) {
        unsigned kind = data[i++];
        if (!kind) break;
        if (kind == 1) continue;
        if (i >= header || data[i] < 2 || i - 1 + data[i] > header) break;
        if (kind == 2 && data[i] == 4 && u16(data + i + 1))
            return u16(data + i + 1);
        i += data[i] - 1;
    }
    return 536;
}
void begin_connection(const OpenRequest& request) {
    c = {};
    c.state = State::syn_received;
    c.port = request.port;
    c.peer = request.peer;
    c.mss = request.mss;
    c.peer_window = request.window;
    c.receive_next = request.seq + 1;
    c.send_next = initial_seq += 65537;
    queue(syn | ack);
}
void consume(uint32_t seq, Byte flags, const Byte* data, unsigned length) {
    // 只交付连续字节。重复前缀跳过，缺口后的字节留给对端重传。
    if (!before(c.receive_next, seq) && !c.receive_eof) {
        unsigned skip = c.receive_next - seq;
        for (; skip < length && c.used < sizeof(c.buffer); ++skip) {
            c.buffer[(c.begin + c.used++) % sizeof(c.buffer)] = data[skip];
            ++c.receive_next;
        }
        if ((flags & fin) && seq + length == c.receive_next) {
            ++c.receive_next;
            c.receive_eof = true;
        }
    }
    emit(c.send_next, ack);
    kernel::wake_channel(&stream);
}
}
void configure(bool drop_data) { drop_once = drop_data; }
bool ready() { return c.state == State::connected && !c.owned && !c.closing; }
int read_events() {
    if (c.state != State::connected) return OS_POLLERR | OS_POLLHUP;
    return (c.used || c.receive_eof ? OS_POLLIN : 0) | (c.receive_eof ? OS_POLLHUP : 0);
}
void abandon_listener() {
    waiting = {};
    if (!c.owned && !c.closing && occupied()) { emit(c.send_next, rst | ack); fail(); }
}
void take() { c.owned = true; }
void close() {
    c.owned = false;
    if (c.state == State::failed) { c.state = State::closed; return; }
    c.closing = true;
    advance_close();
}
files::Result read(void* output, size_t size) {
    if (c.state != State::connected) return {-1};
    if (!c.used) return c.receive_eof ? files::Result{0} : files::Result{0, &stream};
    unsigned n = size < c.used ? size : c.used;
    auto* out = static_cast<Byte*>(output);
    for (unsigned i = 0; i < n; ++i) out[i] = c.buffer[(c.begin + i) % sizeof(c.buffer)];
    c.begin = (c.begin + n) % sizeof(c.buffer);
    c.used -= n;
    emit(c.send_next, ack); // 通告释放出的接收窗口。
    return {static_cast<int>(n)};
}
files::Result write(const void* data, size_t size) {
    if (c.state != State::connected || c.closing) return {-1};
    if (c.pending.flags || !c.peer_window) return {0, &stream};
    unsigned n = size < payload_limit ? size : payload_limit;
    if (n > c.mss) n = c.mss;
    if (n > c.peer_window) n = c.peer_window;
    queue(psh | ack, static_cast<const Byte*>(data), n);
    return {static_cast<int>(n)};
}
void input(Peer peer, const Byte* p, size_t size, uint16_t listening) {
    unsigned header = (p[12] >> 4) * 4;
    if (header < 20 || header > size) return;
    Byte flags = p[13];
    auto port = u16(p + 2);
    auto seq = u32(p + 4), acknowledged = u32(p + 8);
    if (listening && port == listening && (flags & (syn | ack | rst | fin)) == syn) {
        OpenRequest request{peer, port, u16(p + 14), peer_mss(p, header), seq};
        if (!occupied()) {
            waiting = {};
            begin_connection(request);
            return;
        }
        if (peer.port != c.peer.port || peer.ip != c.peer.ip) {
            if (!waiting.port) waiting = request;
            return;
        }
    }
    if (!occupied()) return;
    if (port != c.port || peer.port != c.peer.port || peer.ip != c.peer.ip || c.state == State::failed) return;
    if (flags & rst) { if (seq == c.receive_next) fail(); return; }
    if (flags & syn) {
        if (c.state == State::syn_received && seq + 1 == c.receive_next) transmit();
        return;
    }
    if (!(flags & ack) || before(c.send_next, acknowledged)) return;
    unsigned length = size - header;
    if (c.state == State::syn_received) {
        if (acknowledged != c.send_next || seq != c.receive_next) return;
        c.state = State::connected;
        c.window_seq = seq;
        c.window_ack = acknowledged;
        kernel::wake_channel(&listener);
    } else {
        // 在处理对方的 ACK 前先检查该段是否落在接收窗口。对旧副本只重发累计确认。
        unsigned span = length + bool(flags & fin);
        unsigned window = sizeof(c.buffer) - c.used;
        bool overlaps = span && window && before(seq, c.receive_next + window) &&
                        before(c.receive_next, seq + span);
        bool empty_in_window = !span && (seq == c.receive_next ||
            (window && !before(seq, c.receive_next) && before(seq, c.receive_next + window)));
        if (!overlaps && !empty_in_window) { emit(c.send_next, ack); return; }
    }
    // 一个在途段；累计 ACK 可以确认它的全部或仅确认一段前缀。
    auto& pending = c.pending;
    if (pending.flags && acknowledged == pending.end()) {
        if (pending.flags & fin) c.fin_acked = true;
        pending.flags = 0;
    } else if (pending.length && pending.flags && before(pending.seq, acknowledged) &&
               before(acknowledged, pending.end())) {
        unsigned prefix = acknowledged - pending.seq;
        for (unsigned i = prefix; i < pending.length; ++i) pending.data[i - prefix] = pending.data[i];
        pending.length -= prefix;
        pending.seq = acknowledged;
        pending.age = pending.retries = 0;
    }
    // SND.WL1/WL2：迟到的旧段不能覆盖来自较新段的窗口通告。
    const uint32_t oldest = pending.flags ? pending.seq : c.send_next;
    if (!before(acknowledged, oldest) && (before(c.window_seq, seq) ||
        (c.window_seq == seq && !before(acknowledged, c.window_ack)))) {
        c.peer_window = u16(p + 14);
        c.window_seq = seq;
        c.window_ack = acknowledged;
    }
    kernel::wake_channel(&stream);
    if (length || (flags & fin)) {
        consume(seq, flags, p + header, length);
    }
    advance_close();
}
void timer() {
    if (!occupied() && waiting.port) {
        begin_connection(waiting);
        waiting = {};
    }
    if (c.state != State::syn_received && c.state != State::connected) return;
    if (c.closing && ++c.close_age >= 2048) { fail(); return; }
    auto& p = c.pending;
    if (!p.flags || ++p.age < p.rto) return;
    if (++p.retries > 6) { fail(); return; }
    p.age = 0;
    if (p.rto < 128) p.rto *= 2;
    if (p.length) am::print("tcp: timer retransmitted data\n");
    transmit();
}
}
