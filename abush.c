#include "terminal.h"

#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifndef ABUSH_RUNTIME_ROOT
#define ABUSH_RUNTIME_ROOT "/tmp"
#endif

#if defined(__APPLE__)
#include <util.h>
#elif defined(__FreeBSD__)
#include <libutil.h>
#else
#include <pty.h>
#endif

enum {
    MAX_CLIENTS = 8,
    BLOCK = 4096,
    FRAME_HEADER = 3,
    IO_TIMEOUT = 5000,
    SHUTDOWN_GRACE = 250,
    INPUT_LIMIT = 65536
};

typedef struct {
    Buffer bytes;
    size_t offset;
} Queue;

typedef struct {
    unsigned char bytes[FRAME_HEADER + BLOCK];
    size_t used;
} Frame;

enum ClientState { WAITING, ATTACHED, HISTORY };

typedef struct {
    int fd;
    enum ClientState state;
    Frame frame;
    Queue output;
    int64_t progress;
    bool snapshot;
} Client;

typedef struct {
    Terminal *terminal;
    int listener, master, active;
    pid_t shell;
    struct winsize size;
    Client clients[MAX_CLIENTS];
    Queue input;
} Server;

static volatile sig_atomic_t stopping;
static volatile sig_atomic_t resized;

static int failure(const char *message)
{
    fprintf(stderr, "abush: %s: %s\n", message, strerror(errno));
    return 1;
}

static int64_t now_ms(void)
{
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (int64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static void on_signal(int sig)
{
    if (sig == SIGWINCH)
        resized = 1;
    else
        stopping = sig;
}

static void handle(int sig, void (*handler)(int))
{
    struct sigaction action = { .sa_handler = handler };
    sigemptyset(&action.sa_mask);
    sigaction(sig, &action, NULL);
}

static int descriptor(int fd, bool nonblocking)
{
    if (fd < 0)
        return -1;
    int flags = nonblocking ? fcntl(fd, F_GETFL) : 0;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
        (nonblocking && (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0))) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

static bool private_pipe(int ends[2])
{
    if (pipe(ends) < 0)
        return false;
    if (fcntl(ends[0], F_SETFD, FD_CLOEXEC) == 0 &&
        fcntl(ends[1], F_SETFD, FD_CLOEXEC) == 0)
        return true;
    int error = errno;
    close(ends[0]);
    close(ends[1]);
    errno = error;
    return false;
}

static bool write_all(int fd, const void *data, size_t len)
{
    const char *bytes = data;
    while (len) {
        ssize_t n = write(fd, bytes, len);
        if (n > 0) {
            bytes += n;
            len -= (size_t)n;
        } else if (n == 0 || errno != EINTR || stopping) {
            return false;
        }
    }
    return true;
}

static size_t pending(const Queue *queue)
{
    return queue->bytes.len - queue->offset;
}

static void compact(Queue *queue)
{
    if (queue->offset) {
        size_t len = pending(queue);
        if (len)
            memmove(queue->bytes.data, queue->bytes.data + queue->offset, len);
        queue->bytes.len = len;
        queue->offset = 0;
    }
}

static int flush(int fd, Queue *queue)
{
    if (!pending(queue))
        return 0;
    ssize_t n = write(fd, queue->bytes.data + queue->offset, pending(queue));
    if (n > 0) {
        queue->offset += (size_t)n;
        if (!pending(queue))
            queue->offset = queue->bytes.len = 0;
        return 1;
    }
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
        return 0;
    return -1;
}

static ssize_t read_some(int fd, void *data, size_t size)
{
    ssize_t n = read(fd, data, size);
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
        return -2;
    return n;
}

static bool enqueue_frame(Queue *queue, unsigned char type, const void *payload, size_t len)
{
    unsigned char header[] = { type, (unsigned char)(len >> 8), (unsigned char)len };
    compact(queue);
    return append(&queue->bytes, header, sizeof header) && append(&queue->bytes, payload, len);
}

static size_t payload_size(const Frame *frame)
{
    return ((size_t)frame->bytes[1] << 8) | frame->bytes[2];
}

/* Return one complete frame, preserving short reads across poll iterations. */
static int read_frame(int fd, Frame *frame)
{
    while (true) {
        size_t end = FRAME_HEADER;
        if (frame->used >= FRAME_HEADER) {
            size_t len = payload_size(frame);
            if (len > BLOCK)
                return -1;
            end += len;
        }
        if (frame->used == end && frame->used >= FRAME_HEADER)
            return 1;
        ssize_t n = read_some(fd, frame->bytes + frame->used, end - frame->used);
        if (n <= 0)
            return n == -2 ? 0 : -1;
        frame->used += (size_t)n;
    }
}

static struct winsize screen_size(unsigned rows, unsigned cols)
{
    return (struct winsize){
        .ws_row = (unsigned short)(rows > MAX_ROWS ? MAX_ROWS : rows ? rows : 24),
        .ws_col = (unsigned short)(cols > MAX_COLS ? MAX_COLS : cols ? cols : 80)
    };
}

static struct winsize tty_size(int tty)
{
    struct winsize size = {0};
    ioctl(tty, TIOCGWINSZ, &size);
    return screen_size(size.ws_row, size.ws_col);
}

static bool send_size(Queue *queue, unsigned char type, struct winsize size)
{
    unsigned char data[] = { (unsigned char)(size.ws_row >> 8), (unsigned char)size.ws_row,
                             (unsigned char)(size.ws_col >> 8), (unsigned char)size.ws_col };
    return enqueue_frame(queue, type, data, sizeof data);
}

static void resize(Server *server, const unsigned char *bytes)
{
    struct winsize size = screen_size((unsigned)bytes[0] << 8 | bytes[1],
                                      (unsigned)bytes[2] << 8 | bytes[3]);
    if (size.ws_row == server->size.ws_row && size.ws_col == server->size.ws_col)
        return;
    server->size = size;
    terminal_resize(server->terminal, size.ws_row, size.ws_col);
    ioctl(server->master, TIOCSWINSZ, &size);
}

static void disconnect(Server *server, int index)
{
    Client *client = &server->clients[index];
    if (server->active == index)
        server->active = -1;
    close(client->fd);
    free(client->output.bytes.data);
    *client = (Client){ .fd = -1 };
}

static void accept_client(Server *server)
{
    int fd = descriptor(accept(server->listener, NULL, NULL), true);
    if (fd < 0)
        return;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (server->clients[i].fd < 0) {
            server->clients[i] = (Client){ .fd = fd, .progress = now_ms() };
            return;
        }
    }
    close(fd);
}

static bool handle_frame(Server *server, int index)
{
    Client *client = &server->clients[index];
    Frame *frame = &client->frame;
    size_t len = payload_size(frame);
    unsigned char type = frame->bytes[0];
    const unsigned char *data = frame->bytes + FRAME_HEADER;
    frame->used = 0;

    if (client->state == WAITING && type == 'H' && len == 0) {
        client->state = HISTORY;
        return terminal_history(server->terminal, &client->output.bytes);
    }
    if (client->state == WAITING && type == 'A' && len == 4) {
        if (server->active >= 0)
            disconnect(server, server->active);
        server->active = index;
        client->state = ATTACHED;
        client->snapshot = true;
        resize(server, data);
        return true;
    }
    if (client->state == ATTACHED && type == 'R' && len == 4) {
        resize(server, data);
        return true;
    }
    if (client->state == ATTACHED && type == 'I' && len > 0) {
        compact(&server->input);
        return append(&server->input.bytes, data, len);
    }
    return false;
}

static bool render_client(Server *server, Client *client)
{
    if (pending(&client->output))
        return true;
    if (!terminal_render(server->terminal, &client->output.bytes, client->snapshot))
        return false;
    client->snapshot = false;
    if (pending(&client->output))
        client->progress = now_ms();
    return true;
}

static void serve_clients(Server *server, const struct pollfd *events)
{
    int64_t now = now_ms();
    for (int i = 0; i < MAX_CLIENTS; i++) {
        Client *client = &server->clients[i];
        short revents = events[i].revents;
        if (client->fd < 0)
            continue;
        if ((revents & (POLLERR | POLLHUP | POLLNVAL)) ||
            ((client->state == WAITING || pending(&client->output)) &&
             now - client->progress >= IO_TIMEOUT)) {
            disconnect(server, i);
            continue;
        }
        if (revents & POLLIN) {
            int result = read_frame(client->fd, &client->frame);
            if (result < 0 || (result > 0 && !handle_frame(server, i))) {
                disconnect(server, i);
                continue;
            }
        }
        if (revents & POLLOUT) {
            int result = flush(client->fd, &client->output);
            if (result < 0) {
                disconnect(server, i);
                continue;
            }
            if (result > 0)
                client->progress = now;
        }
        if (client->state == HISTORY && !pending(&client->output))
            disconnect(server, i);
        else if (client->state == ATTACHED && !render_client(server, client))
            disconnect(server, i);
    }
}

static void server_loop(Server *server)
{
    int64_t ending = 0;
    while (!stopping && (!ending || now_ms() < ending)) {
        struct pollfd fds[2 + MAX_CLIENTS] = {
            { .fd = server->listener, .events = ending ? 0 : POLLIN },
            { .fd = server->master, .events = POLLIN | (pending(&server->input) ? POLLOUT : 0) }
        };
        for (int i = 0; i < MAX_CLIENTS; i++) {
            Client *client = &server->clients[i];
            bool can_read = client->state == WAITING ||
                (client->state == ATTACHED && pending(&server->input) < INPUT_LIMIT);
            fds[i + 2] = (struct pollfd){ .fd = client->fd,
                .events = (can_read ? POLLIN : 0) | (pending(&client->output) ? POLLOUT : 0) };
        }
        if (poll(fds, 2 + MAX_CLIENTS, ending ? 25 : 100) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            unsigned char data[BLOCK];
            ssize_t n = read_some(server->master, data, sizeof data);
            if (n > 0) {
                compact(&server->input);
                if (!terminal_feed(server->terminal, data, (size_t)n, &server->input.bytes))
                    break;
            } else if (n != -2) {
                close(server->master);
                server->master = -1;
                if (!ending)
                    ending = now_ms() + SHUTDOWN_GRACE;
            }
        }
        if (server->master >= 0 && (fds[1].revents & POLLOUT) &&
            flush(server->master, &server->input) < 0 && !ending)
            ending = now_ms() + SHUTDOWN_GRACE;
        if (!ending && waitpid(server->shell, NULL, WNOHANG) == server->shell)
            ending = now_ms() + SHUTDOWN_GRACE;
        serve_clients(server, fds + 2);
        if (!ending && (fds[0].revents & POLLIN))
            accept_client(server);
    }
}

static struct sockaddr_un socket_address(const char *path)
{
    struct sockaddr_un address = { .sun_family = AF_UNIX };
#if defined(__APPLE__) || defined(__FreeBSD__)
    address.sun_len = sizeof address;
#endif
    memcpy(address.sun_path, path, strlen(path) + 1);
    return address;
}

static int connect_socket(const char *path)
{
    struct sockaddr_un address = socket_address(path);
    int fd = descriptor(socket(AF_UNIX, SOCK_STREAM, 0), false);
    if (fd < 0)
        return -1;
    if (connect(fd, (struct sockaddr *)&address, sizeof address) == 0)
        return fd;
    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

static int listen_socket(const char *path)
{
    struct sockaddr_un address = socket_address(path);
    int fd = descriptor(socket(AF_UNIX, SOCK_STREAM, 0), true);
    if (fd < 0)
        return -1;
    bool bound = bind(fd, (struct sockaddr *)&address, sizeof address) == 0;
    if (bound && listen(fd, MAX_CLIENTS) == 0)
        return fd;
    int error = errno;
    if (bound)
        unlink(path);
    close(fd);
    errno = error;
    return -1;
}

static void spawn_shell(int error_fd, const struct passwd *account, const char *name)
{
    handle(SIGHUP, SIG_DFL);
    handle(SIGINT, SIG_DFL);
    handle(SIGQUIT, SIG_DFL);
    handle(SIGTERM, SIG_DFL);
    handle(SIGPIPE, SIG_DFL);
    const char *shell = *account->pw_shell ? account->pw_shell : "/bin/sh";
    const char *tty = ttyname(STDIN_FILENO);
    if (chdir(account->pw_dir) == 0 && setenv("TERM", "xterm-256color", 1) == 0 &&
        (!tty || setenv("SSH_TTY", tty, 1) == 0)) {
        unsetenv("COLUMNS");
        unsetenv("LINES");
        execl(shell, name, "-i", (char *)NULL);
    }
    int error = errno;
    write_all(error_fd, &error, sizeof error);
    _exit(1);
}

static bool launch_shell(Server *server, int ready, struct termios *tty)
{
    struct passwd *account = getpwuid(getuid());
    if (!account) {
        errno = ENOENT;
        return false;
    }
    const char *base = strrchr(account->pw_shell, '/');
    char name[128];
    int len = snprintf(name, sizeof name, "-%s", base ? base + 1 : "sh");
    if (len < 0 || (size_t)len >= sizeof name) {
        errno = ENAMETOOLONG;
        return false;
    }
    int error_pipe[2];
    if (!private_pipe(error_pipe))
        return false;
    int master;
    pid_t pid = forkpty(&master, NULL, tty, &server->size);
    if (pid == 0) {
        close(error_pipe[0]);
        close(ready);
        close(server->listener);
        spawn_shell(error_pipe[1], account, name);
    }
    int error = errno;
    close(error_pipe[1]);
    if (pid >= 0) {
        ssize_t n;
        do {
            n = read(error_pipe[0], &error, sizeof error);
        } while (n < 0 && errno == EINTR);
        if (n == 0) {
            server->shell = pid;
            server->master = descriptor(master, true);
            error = errno;
        } else {
            if (n != (ssize_t)sizeof error)
                error = EIO;
            close(master);
        }
    }
    close(error_pipe[0]);
    errno = error;
    return server->master >= 0;
}

static void daemon_main(const char *path, int ready, struct termios *tty, struct winsize size)
{
    int error = 0;
    Server server = { .active = -1, .master = -1, .listener = -1, .size = size };
    for (int i = 0; i < MAX_CLIENTS; i++)
        server.clients[i].fd = -1;
    handle(SIGHUP, SIG_IGN);
    handle(SIGTERM, on_signal);
    handle(SIGINT, on_signal);
    umask(077);
    int null = open("/dev/null", O_RDWR);
    if (null < 0 || dup2(null, 0) < 0 || dup2(null, 1) < 0 || dup2(null, 2) < 0) {
        error = errno;
    } else {
        if (null > 2)
            close(null);
        server.terminal = terminal_new(size.ws_row, size.ws_col);
        if (!server.terminal)
            error = ENOMEM;
        else if ((server.listener = listen_socket(path)) < 0 || !launch_shell(&server, ready, tty))
            error = errno;
    }
    if (error && server.listener >= 0) {
        unlink(path);
        close(server.listener);
        server.listener = -1;
    }
    bool ready_sent = write_all(ready, &error, sizeof error);
    close(ready);
    if (!error && ready_sent)
        server_loop(&server);
    if (server.listener >= 0) {
        unlink(path);
        close(server.listener);
    }
    if (server.master >= 0)
        close(server.master);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (server.clients[i].fd >= 0)
            disconnect(&server, i);
    }
    terminal_free(server.terminal);
    free(server.input.bytes.data);
    _exit(error ? 1 : 0);
}

static bool start_daemon(const char *path, int lock, struct termios *tty, struct winsize size)
{
    int ready[2];
    if (!private_pipe(ready))
        return false;
    pid_t launcher = fork();
    if (launcher == 0) {
        close(lock);
        close(ready[0]);
        handle(SIGHUP, SIG_IGN);
        int error;
        if (setsid() >= 0) {
            pid_t daemon = fork();
            if (daemon == 0)
                daemon_main(path, ready[1], tty, size);
            if (daemon > 0)
                _exit(0);
        }
        error = errno;
        write_all(ready[1], &error, sizeof error);
        _exit(1);
    }
    int error = errno;
    close(ready[1]);
    if (launcher > 0) {
        while (waitpid(launcher, NULL, 0) < 0 && errno == EINTR)
            ;
        ssize_t n;
        do {
            n = read(ready[0], &error, sizeof error);
        } while (n < 0 && errno == EINTR && !stopping);
        if (n != (ssize_t)sizeof error)
            error = EIO;
    }
    close(ready[0]);
    errno = error;
    return error == 0;
}

static bool private_owner(const struct stat *info)
{
    return info->st_uid == getuid() && !(info->st_mode & 077);
}

static int session_socket(bool attach, struct termios *tty, struct winsize size)
{
    char directory[sizeof ((struct sockaddr_un *)0)->sun_path];
    char path[sizeof ((struct sockaddr_un *)0)->sun_path];
    /* Preserve the socket path so this client can reattach to existing sessions. */
    int len = snprintf(directory, sizeof directory, "%s/sshession-%lu", ABUSH_RUNTIME_ROOT,
                       (unsigned long)getuid());
    if (len < 0 || (size_t)len >= sizeof directory ||
        (size_t)len + sizeof "/terminal.sock" > sizeof path) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(path, directory, (size_t)len);
    memcpy(path + len, "/terminal.sock", sizeof "/terminal.sock");
    if (attach && mkdir(directory, 0700) < 0 && errno != EEXIST)
        return -1;
    int dir = open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0)
        return -1;

    struct stat info;
    int lock = -1, fd = -1;
    if (fstat(dir, &info) < 0)
        goto done;
    if (!private_owner(&info)) {
        errno = EPERM;
        goto done;
    }
    lock = openat(dir, "start.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock < 0 || fstat(lock, &info) < 0)
        goto done;
    if (!S_ISREG(info.st_mode) || !private_owner(&info)) {
        errno = EPERM;
        goto done;
    }
    if (flock(lock, LOCK_EX) < 0)
        goto done;
    fd = connect_socket(path);
    if (fd >= 0 || !attach || (errno != ENOENT && errno != ECONNREFUSED))
        goto done;

    if (fstatat(dir, "terminal.sock", &info, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISSOCK(info.st_mode) || info.st_uid != getuid()) {
            errno = EPERM;
            goto done;
        }
        if (unlinkat(dir, "terminal.sock", 0) < 0 && errno != ENOENT)
            goto done;
    } else if (errno != ENOENT) {
        goto done;
    }
    close(dir);
    dir = -1;
    if (start_daemon(path, lock, tty, size))
        fd = connect_socket(path);

done:
    {
        int error = errno;
        if (lock >= 0)
            close(lock);
        if (dir >= 0)
            close(dir);
        errno = error;
    }
    return fd;
}

static int print_history(int fd)
{
    const unsigned char request[] = { 'H', 0, 0 };
    if (!write_all(fd, request, sizeof request))
        return failure("request history");
    char bytes[BLOCK];
    ssize_t n;
    while ((n = read(fd, bytes, sizeof bytes)) != 0) {
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return failure("read history");
        }
        if (!write_all(STDOUT_FILENO, bytes, (size_t)n))
            return failure("write history");
    }
    return 0;
}

static void tty_sequence(int tty, const char *sequence)
{
    Queue out = { .bytes = { .data = (char *)sequence, .len = strlen(sequence) } };
    int64_t deadline = now_ms() + SHUTDOWN_GRACE;
    while (pending(&out) && now_ms() < deadline) {
        struct pollfd event = { .fd = tty, .events = POLLOUT };
        if (poll(&event, 1, 25) > 0 && flush(tty, &out) < 0)
            break;
    }
}

static bool attach_loop(int fd, int tty, Queue *to_server)
{
    Queue to_tty = {0};
    bool ok = true, disconnected = false;
    while (!stopping && (!disconnected || pending(&to_tty))) {
        if (resized && !disconnected) {
            resized = 0;
            if (!send_size(to_server, 'R', tty_size(tty))) {
                ok = false;
                break;
            }
        }
        struct pollfd events[] = {
            { .fd = disconnected ? -1 : fd,
              .events = (!pending(&to_tty) ? POLLIN : 0) | (pending(to_server) ? POLLOUT : 0) },
            { .fd = tty, .events = (!disconnected && !pending(to_server) ? POLLIN : 0) |
                                   (pending(&to_tty) ? POLLOUT : 0) }
        };
        if (poll(events, 2, 100) < 0) {
            if (errno == EINTR)
                continue;
            ok = false;
            break;
        }
        unsigned char bytes[BLOCK];
        if ((events[0].revents & (POLLIN | POLLHUP | POLLERR)) && !pending(&to_tty)) {
            ssize_t count = read_some(fd, bytes, sizeof bytes);
            if (count > 0) {
                if (!append(&to_tty.bytes, bytes, (size_t)count)) {
                    ok = false;
                    break;
                }
            } else if (count != -2) {
                disconnected = true;
            }
        }
        if ((events[0].revents & POLLOUT) && flush(fd, to_server) < 0)
            disconnected = true;
        if ((events[1].revents & POLLOUT) && flush(tty, &to_tty) < 0)
            break;
        if (events[1].revents & (POLLHUP | POLLERR | POLLNVAL))
            break;
        if (!disconnected && (events[1].revents & POLLIN)) {
            ssize_t count = read_some(tty, bytes, sizeof bytes);
            if (count == 0 || count == -1)
                break;
            if (count > 0 && !enqueue_frame(to_server, 'I', bytes, (size_t)count)) {
                ok = false;
                break;
            }
        }
    }
    free(to_tty.bytes.data);
    return ok;
}

static int attach_terminal(void)
{
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "abush: attach requires a terminal (use ssh -t)\n");
        return 1;
    }
    int tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (tty < 0)
        return failure("open terminal");
    struct termios original;
    if (tcgetattr(tty, &original) < 0)
        return failure("read terminal settings");
    struct winsize size = tty_size(tty);
    close(tty);
    int fd = session_socket(true, &original, size);
    if (fd < 0)
        return failure("start or attach the remote session");
    if (descriptor(fd, true) < 0)
        return failure("configure session socket");
    tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (tty < 0)
        return failure("reopen terminal");

    Queue to_server = {0};
    if (!send_size(&to_server, 'A', size))
        return failure("prepare attachment");
    struct termios raw = original;
    cfmakeraw(&raw);
    if (tcsetattr(tty, TCSANOW, &raw) < 0)
        return failure("set raw terminal mode");
    tty_sequence(tty, "\033[?1049h\033[?6l\033[r\033(B\017");
    bool ok = attach_loop(fd, tty, &to_server);
    int error = errno;
    tty_sequence(tty, "\033[0m\033[?1l\033>\033[?9l\033[?1000l\033[?1002l\033[?1003l"
                 "\033[?1004l\033[?1005l\033[?1006l\033[?1015l\033[?2004l"
                 "\033[?25h\033[?7h\033[?1049l");
    tcsetattr(tty, TCSANOW, &original);
    close(fd);
    close(tty);
    free(to_server.bytes.data);
    if (!ok) {
        errno = error;
        return failure("relay terminal");
    }
    return stopping ? 128 + stopping : 0;
}

int main(int argc, char *argv[])
{
    if (argc != 2 || (strcmp(argv[1], "attach") && strcmp(argv[1], "history"))) {
        fprintf(stderr, "usage: abush attach|history\n");
        return 2;
    }
    setlocale(LC_CTYPE, "");
    if (MB_CUR_MAX == 1 && !setlocale(LC_CTYPE, "C.UTF-8"))
        setlocale(LC_CTYPE, "en_US.UTF-8");
    handle(SIGPIPE, SIG_IGN);
    if (strcmp(argv[1], "attach") == 0) {
        handle(SIGHUP, on_signal);
        handle(SIGTERM, on_signal);
        handle(SIGINT, on_signal);
        handle(SIGQUIT, on_signal);
        handle(SIGWINCH, on_signal);
        return attach_terminal();
    }
    int fd = session_socket(false, NULL, (struct winsize){0});
    if (fd < 0) {
        if (errno == ENOENT || errno == ECONNREFUSED) {
            fprintf(stderr, "abush: no active session\n");
            return 1;
        }
        return failure("connect to remote session");
    }
    int status = print_history(fd);
    close(fd);
    return status;
}
