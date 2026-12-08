#include "lib.h"

enum { max_commands = 4, max_args = 8, line_capacity = 256 };
enum Token { end, word, pipeline, redirect_in, redirect_out, append, invalid };

struct Command {
    char* argv[max_args + 1];
    const char* input;
    const char* output;
    int count, append;
};

static int space(char c) { return c == ' ' || c == '\t'; }
static int special(char c) { return c == '<' || c == '>' || c == '|'; }

static enum Token next_token(const char** source, char** storage) {
    const char* text = *source;
    while (space(*text)) ++text;
    *source = text + (*text != 0);
    if (!*text) return end;
    if (*text == '|') return pipeline;
    if (*text == '<') return redirect_in;
    if (*text == '>') {
        if (text[1] != '>') return redirect_out;
        ++*source;
        return append;
    }

    char quote = 0;
    while (*text && (quote || (!space(*text) && !special(*text)))) {
        const char c = *text++;
        if (quote && c == quote) { quote = 0; continue; }
        if (!quote && (c == '\'' || c == '"')) { quote = c; continue; }
        *(*storage)++ = c;
    }
    *(*storage)++ = 0;
    *source = text;
    return quote ? invalid : word;
}

static int parse(const char* line, char* storage, struct Command* commands) {
    int index = 0;
    enum Token redirect = end;
    for (;;) {
        char* value = storage;
        const enum Token token = next_token(&line, &storage);
        struct Command* command = &commands[index];
        if (token == invalid || (redirect && token != word)) return -1;
        if (token == end) return command->count ? index + 1 : index ? -1 : 0;
        if (token == pipeline) {
            if (!command->count || index + 1 == max_commands) return -1;
            ++index;
            continue;
        }
        if (token != word) { redirect = token; continue; }
        if (redirect == redirect_in) command->input = value;
        else if (redirect) { command->output = value; command->append = redirect == append; }
        else {
            if (command->count == max_args) return -1;
            command->argv[command->count++] = value;
        }
        redirect = end;
    }
}

static int file_redirect(long destination, const char* path, long flags) {
    if (!path) return 0;
    const long fd = open(path, flags, 0644);
    if (fd < 0) return -1;
    if (fd == destination) return 0;
    close(destination);
    const long alias = dup(fd);
    close(fd);
    return alias == destination ? 0 : -1;
}

static _Noreturn void run(struct Command* command, int from, int ends[2]) {
    if (from >= 0) {
        close(0);
        if (dup(from) != 0) exit(1);
        close(from);
    }
    if (ends[1] >= 0) {
        close(ends[0]);
        close(1);
        if (dup(ends[1]) != 1) exit(1);
        close(ends[1]);
    }
    if (file_redirect(0, command->input, O_RDONLY) ||
        file_redirect(1, command->output, O_WRONLY | O_CREAT | (command->append ? O_APPEND : O_TRUNC))) {
        print(2, "sh: redirection failed\n");
        exit(1);
    }
    const char* name = command->argv[0];
    int explicit_path = 0;
    for (size_t i = 0; name[i]; ++i) if (name[i] == '/') explicit_path = 1;
    if (explicit_path) execve(name, command->argv, NULL);
    else {
        char path[128] = "/bin/";
        size_t i = 0;
        while (name[i] && i + 6 < sizeof(path)) { path[5 + i] = name[i]; ++i; }
        if (!name[i]) execve(path, command->argv, NULL);
    }
    print(2, "sh: exec failed\n");
    exit(127);
}

static int run_pipeline(struct Command* commands, int count) {
    int previous = -1;
    long children[max_commands];
    int launched = 0;
    int result = 0;
    for (int i = 0; i < count; ++i) {
        int ends[2] = {-1, -1};
        if (i + 1 < count && pipe(ends)) { result = 1; break; }
        const long pid = fork();
        if (!pid) run(&commands[i], previous, ends);
        if (previous >= 0) close(previous);
        previous = ends[0];
        if (ends[1] >= 0) close(ends[1]);
        if (pid < 0) { result = 1; break; }
        children[launched++] = pid;
    }
    if (previous >= 0) close(previous);
    for (int i = 0; i < launched; ++i) {
        int status = 0;
        if (waitpid(children[i], &status, 0) != children[i] || status) result = 1;
    }
    return result;
}

static int builtin(const struct Command* command) {
    const char* verb = command->argv[0];
    if (same(verb, "exit")) return 2;
    long result;
    if (same(verb, "cd")) result = call1(SYS_CHDIR, (uintptr_t)(command->count == 2 ? command->argv[1] : "/"));
    else if (same(verb, "mkdir")) result = command->count == 2 ? call1(SYS_MKDIR, (uintptr_t)command->argv[1]) : -1;
    else if (same(verb, "rm")) result = command->count == 2 ? call1(SYS_UNLINK, (uintptr_t)command->argv[1]) : -1;
    else if (same(verb, "ln")) result = command->count == 3 ?
        call4(SYS_LINK, (uintptr_t)command->argv[1], (uintptr_t)command->argv[2], 0, 0) : -1;
    else return 0;
    if (result) print(2, "sh: builtin failed\n");
    return 1;
}

int main(void) {
    for (;;) {
        struct Command commands[max_commands] = {0};
        char line[line_capacity], words[line_capacity * 2];
        size_t used = 0;
        int overflow = 0;
        print(1, "os> ");
        for (;;) {
            char c;
            if (read(0, &c, 1) != 1 || c == 4) return 0;
            if (c == '\n' || c == '\r') break;
            if (c == 8 || c == 127) {
                if (used) { --used; print(1, "\b \b"); }
            } else if (used + 1 < sizeof(line)) {
                line[used++] = c;
                write_all(1, &c, 1);
            }
            else overflow = 1;
        }
        print(1, "\n");
        line[used] = 0;
        if (overflow) { print(2, "sh: line too long\n"); continue; }
        const int count = parse(line, words, commands);
        if (count < 0) { print(2, "sh: syntax error\n"); continue; }
        if (!count) continue;
        if (count == 1 && !commands[0].input && !commands[0].output) {
            const int action = builtin(&commands[0]);
            if (action == 2) return 0;
            if (action) continue;
        }
        if (run_pipeline(commands, count)) print(2, "sh: command failed\n");
    }
}
