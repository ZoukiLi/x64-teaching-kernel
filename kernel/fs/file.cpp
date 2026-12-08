#include "file.hpp"
#include "kernel/net/socket.hpp"
#include "abi.h"
#include "am/am.hpp"
#include "kernel/task/scheduler.hpp"

namespace files {
namespace {

enum class Type { disk, pipe, console_input, console_output, socket };

struct Ring {
    unsigned char data[512];
    size_t begin, used;

    void push(unsigned char value) {
        data[(begin + used) % sizeof(data)] = value;
        ++used;
    }
    unsigned char pop() {
        const auto value = data[begin];
        begin = (begin + 1) % sizeof(data);
        --used;
        return value;
    }
    bool full() const { return used == sizeof(data); }
};

struct Pipe {
    Ring ring;
    bool reader, writer;
};

} // namespace

struct Description {
    Type type;
    unsigned references;
    fs::Inode inode;
    size_t offset;
    Pipe* input;
    bool readable, writable, append;
    Pipe* output = nullptr;
    net::Socket* socket = nullptr;
    int socket_type = 0;
    uint16_t port = 0;
};

namespace {

Description descriptions[96], console_in{Type::console_input, 0, 0, 0, nullptr, true, false, false},
    console_out{Type::console_output, 0, 0, 0, nullptr, false, true, false};
Pipe pipes[16];
Ring console_buffer;
unsigned directories[65];

Description* get(Table& table, uint64_t fd) {
    return fd < sizeof(table.fds->descriptor) / sizeof(*table.fds->descriptor) ? table.fds->descriptor[fd] : nullptr;
}

int vacant(Table& table, int begin = 0) {
    const int limit = sizeof(table.fds->descriptor) / sizeof(*table.fds->descriptor);
    for (int fd = begin; fd < limit; ++fd) if (!table.fds->descriptor[fd]) return fd;
    return -1;
}

Description* spare(Description* skip = nullptr) {
    for (auto& file : descriptions) if (!file.references && &file != skip) return &file;
    return nullptr;
}

bool referenced(fs::Inode inode) {
    if (directories[inode]) return true;
    for (const auto& file : descriptions) {
        if (file.references && file.type == Type::disk && file.inode == inode) return true;
    }
    return false;
}

bool reap_if_closed(fs::Inode inode) { return referenced(inode) || fs::reap(inode); }

int close_description(Description& file) {
    if (--file.references) return 0;
    if (file.type == Type::disk) return reap_if_closed(file.inode) ? 0 : -1;
    if (file.socket) net::close(*file.socket);
    if (file.input) {
        file.input->reader = false;
        kernel::wake_channel(&file.input->writer);
    }
    if (file.output) {
        file.output->writer = false;
        kernel::wake_channel(&file.output->reader);
    }
    return 0;
}

int move_out(Ring& buffer, void* output, size_t count) {
    if (count > buffer.used) count = buffer.used;
    auto* bytes = static_cast<unsigned char*>(output);
    for (size_t i = 0; i < count; ++i) bytes[i] = buffer.pop();
    return static_cast<int>(count);
}

} // namespace

// 每个用户 task 至多持有一份，clone 构造期间也计入 task 限额。
template<class T>
T* new_resource() {
    static T pool[OS_TASK_LIMIT + 1];
    for (auto& value : pool) if (!value.refs) {
        value = {};
        value.refs = 1;
        return &value;
    }
    am::halt(1);
}

void init(Table& table) {
    table = {new_resource<FdTable>(), new_resource<Directory>()};
    table.dir->cwd = fs::root;
    ++directories[fs::root];
    table.fds->descriptor[0] = &console_in;
    table.fds->descriptor[1] = table.fds->descriptor[2] = &console_out;
    ++console_in.references;
    console_out.references += 2;
}

void inherit(Table& child, const Table& parent, bool share_fds, bool share_dir) {
    if (share_fds) {
        child.fds = parent.fds;
        ++child.fds->refs;
    } else {
        child.fds = new_resource<FdTable>();
        for (unsigned i = 0; i < OS_FD_LIMIT; ++i) {
            auto* file = child.fds->descriptor[i] = parent.fds->descriptor[i];
            if (file) ++file->references;
        }
    }
    if (share_dir) {
        child.dir = parent.dir;
        ++child.dir->refs;
    } else {
        child.dir = new_resource<Directory>();
        child.dir->cwd = parent.dir->cwd;
        ++directories[child.dir->cwd];
    }
}

void unshare_fds(Table& table) {
    if (table.fds->refs == 1) return;
    Table private_table{};
    inherit(private_table, table, false, true);
    close_all(table);
    table = private_table;
}

void close_all(Table& table) {
    if (table.fds && !--table.fds->refs) {
        for (auto* file : table.fds->descriptor) if (file) close_description(*file);
    }
    if (table.dir && !--table.dir->refs) --directories[table.dir->cwd];
    table = {};
}

int open(Table& table, const char* path, uint64_t flags) {
    if ((flags & 3) == 3 || (flags & ~(uint64_t{3} | O_CREAT | O_TRUNC | O_APPEND))) return -1;
    const bool readable = (flags & 3) != O_WRONLY;
    const bool writable = (flags & 3) != O_RDONLY;
    if (!writable && (flags & (O_TRUNC | O_APPEND))) return -1;
    const auto fd = vacant(table);
    auto* file = spare();
    if (fd < 0 || !file) return -1;
    auto inode = fs::lookup(table.dir->cwd, path);
    if (!inode && (flags & O_CREAT)) inode = fs::create(table.dir->cwd, path, fs::regular);
    fs::Info info;
    if (!fs::stat(inode, info) || (info.type == fs::directory && writable)) return -1;
    if ((flags & O_TRUNC) && !fs::truncate(inode)) return -1;
    *file = {Type::disk, 1, inode, 0, nullptr, readable, writable, bool(flags & O_APPEND)};
    table.fds->descriptor[fd] = file;
    return fd;
}

int close(Table& table, uint64_t fd) {
    auto* file = get(table, fd);
    if (!file) return -1;
    table.fds->descriptor[fd] = nullptr;
    kernel::wake_channel(file);
    if (file->input) kernel::wake_channel(&file->input->reader);
    if (file->output) kernel::wake_channel(&file->output->writer);
    if (file->socket) kernel::wake_channel(file->socket);
    if (file->type == Type::console_input) kernel::wake_channel(&console_buffer);
    return close_description(*file);
}

int poll_read(Table& table, const os_pollfd& item, const void*& channel) {
    channel = nullptr;
    if (item.fd < 0) return 0;
    auto* file = get(table, item.fd);
    if (!file) return OS_POLLNVAL;
    if (item.events & ~OS_POLLIN) return OS_POLLERR;
    int events = 0;
    if (file->type == Type::pipe) {
        if (file->input) {
            channel = &file->input->reader;
            if (file->input->ring.used) events |= OS_POLLIN;
            if (!file->input->writer) events |= OS_POLLHUP;
        } else {
            channel = &file->output->writer;
            if (!file->output->reader) events |= OS_POLLERR;
        }
    } else if (file->socket) {
        channel = file->socket;
        events = net::read_events(*file->socket);
    } else if (file->type == Type::console_input) {
        channel = &console_buffer;
        if (console_buffer.used) events = OS_POLLIN;
    } else {
        channel = file;
        if (file->readable) events = OS_POLLIN;
    }
    return events & (item.events | OS_POLLHUP | OS_POLLERR);
}

int dup(Table& table, uint64_t fd) {
    auto* file = get(table, fd);
    const auto new_fd = vacant(table);
    if (!file || new_fd < 0) return -1;
    table.fds->descriptor[new_fd] = file;
    ++file->references;
    return new_fd;
}

bool pipe(Table& table, int (&ends)[2], bool duplex) {
    const auto rd = vacant(table);
    if (rd < 0) return false;
    const auto wr = vacant(table, rd + 1);
    auto* in = spare();
    auto* out = spare(in);
    if (wr < 0 || !in || !out) return false;
    Pipe* forward = nullptr;
    Pipe* reverse = nullptr;
    for (auto& object : pipes) {
        if (object.reader || object.writer) continue;
        if (!forward) forward = &object;
        else { reverse = &object; break; }
        if (!duplex) break;
    }
    if (!forward || (duplex && !reverse)) return false;
    // 两条相反方向的队列组成 socketpair。等所有资源都齐了再发布 fd。
    *forward = {{}, true, true};
    if (reverse) *reverse = {{}, true, true};
    *in = {Type::pipe, 1, 0, 0, forward, true, duplex, false, reverse};
    *out = {Type::pipe, 1, 0, 0, reverse, duplex, true, false, forward};
    table.fds->descriptor[rd] = in;
    table.fds->descriptor[wr] = out;
    ends[0] = rd;
    ends[1] = wr;
    return true;
}

int socket(Table& table, int type) {
    const int fd = vacant(table);
    auto* file = spare();
    if (fd < 0 || !file || (type != SOCK_STREAM && type != SOCK_DGRAM)) return -1;
    *file = {Type::socket, 1, 0, 0, nullptr, false, false, false};
    file->socket_type = type;
    table.fds->descriptor[fd] = file;
    return fd;
}

int bind_socket(Table& table, uint64_t fd, uint16_t port) {
    auto* file = get(table, fd);
    if (!file || !port || !file->socket_type || file->port) return -1;
    for (const auto& other : descriptions)
        if (other.references && other.socket_type == file->socket_type && other.port == port) return -1;
    if (file->socket_type == SOCK_DGRAM) {
        file->socket = net::bind(port, false);
        if (!file->socket) return -1;
        file->readable = file->writable = true;
    }
    file->port = port;
    return 0;
}

int listen(Table& table, uint64_t fd) {
    auto* file = get(table, fd);
    if (!file || file->socket_type != SOCK_STREAM || !file->port) return -1;
    if (!file->socket) file->socket = net::bind(file->port, true);
    return file->socket ? 0 : -1;
}

bool datagram(Table& table, uint64_t fd) {
    auto* file = get(table, fd);
    return file && file->socket_type == SOCK_DGRAM && file->socket;
}

Result accept_socket(Table& table, uint64_t listener) {
    auto* listening = get(table, listener);
    int fd = vacant(table);
    auto* file = spare();
    if (!listening || !listening->socket || fd < 0 || !file) return {-1};
    net::Socket* socket = nullptr;
    auto result = net::accept(*listening->socket, socket);
    if (!socket) return result;
    *file = {Type::socket, 1, 0, 0, nullptr, true, true, false, nullptr, socket};
    table.fds->descriptor[fd] = file;
    return {fd};
}

bool chdir(Table& table, const char* path) {
    const auto inode = fs::lookup(table.dir->cwd, path);
    fs::Info info;
    if (!fs::stat(inode, info) || info.type != fs::directory) return false;
    --directories[table.dir->cwd];
    ++directories[inode];
    table.dir->cwd = inode;
    return true;
}

bool unlink(Table& table, const char* path) {
    const auto inode = fs::lookup(table.dir->cwd, path);
    fs::Inode removed;
    return inode && inode < sizeof(directories) / sizeof(*directories) && !directories[inode] &&
           fs::unlink(table.dir->cwd, path, removed) && reap_if_closed(removed);
}

bool stat(Table& table, uint64_t fd, fs::Info& info) {
    auto* file = get(table, fd);
    return file && file->type == Type::disk && fs::stat(file->inode, info);
}

Description* mappable_file(Table& table, uint64_t fd) {
    auto* file = get(table, fd);
    fs::Info info;
    if (!file || file->type != Type::disk || !file->readable ||
        !fs::stat(file->inode, info) || info.type != fs::regular) return nullptr;
    return file;
}

// fd 和映射各持有自己的引用。最后一份引用消失时，沿用 close 的 inode 回收规则。
void retain_mapping(Description& file) { ++file.references; }
void release_mapping(Description& file) { close_description(file); }

fs::Inode mapping_inode(const Description& file) { return file.inode; }

Result read(Table& table, uint64_t fd, void* output, size_t size) {
    auto* file = get(table, fd);
    if (!file || !file->readable) return {-1};
    if (!size) return {0};
    switch (file->type) {
    case Type::disk: {
        const auto count = fs::read(file->inode, file->offset, output, size);
        if (count > 0) file->offset += static_cast<unsigned>(count);
        return {count};
    }
    case Type::pipe: {
        auto& pipe = *file->input;
        if (!pipe.ring.used && pipe.writer) return {0, &pipe.reader};
        const auto count = move_out(pipe.ring, output, size);
        if (count != 0) kernel::wake_channel(&pipe.writer);
        return {count};
    }
    case Type::console_input:
        if (!console_buffer.used) return {0, &console_buffer};
        return {move_out(console_buffer, output, size)};
    case Type::socket: return net::read(*file->socket, output, size);
    default: return {-1};
    }
}

Result write(Table& table, uint64_t fd, const void* input, size_t size) {
    auto* file = get(table, fd);
    if (!file || !file->writable) return {-1};
    if (!size) return {0};
    const auto* bytes = static_cast<const unsigned char*>(input);
    switch (file->type) {
    case Type::disk: {
        if (file->append) {
            fs::Info info;
            if (!fs::stat(file->inode, info)) return {-1};
            file->offset = info.bytes;
        }
        const auto count = fs::write(file->inode, file->offset, input, size);
        if (count > 0) file->offset += static_cast<unsigned>(count);
        return {count};
    }
    case Type::pipe: {
        auto& pipe = *file->output;
        if (!pipe.reader) return {-1};
        if (pipe.ring.full()) return {0, &pipe.writer};
        size_t count = 0;
        while (count < size && !pipe.ring.full()) pipe.ring.push(bytes[count++]);
        kernel::wake_channel(&pipe.reader);
        return {static_cast<int>(count)};
    }
    case Type::console_output:
        for (size_t i = 0; i < size; ++i) am::put(static_cast<char>(bytes[i]));
        return {static_cast<int>(size)};
    case Type::socket: return net::write(*file->socket, input, size);
    default: return {-1};
    }
}

void receive_console() {
    bool received = false;
    for (;;) {
        const auto value = am::read_char();
        if (value < 0) break;
        // 软件环满时丢弃新输入，但仍排空硬件 FIFO，让下一批输入能产生新的 IRQ 边沿。
        if (console_buffer.full()) continue;
        console_buffer.push(static_cast<unsigned char>(value));
        received = true;
    }
    if (received) kernel::wake_channel(&console_buffer);
}

} // namespace files
