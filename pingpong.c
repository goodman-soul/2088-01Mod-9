#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TRACE_ENV_VAR "PINGPONG_TRACE"
#define TRACE_FILE "pingpong_trace.log"

static bool trace_enabled = false;
static int trace_fd = -1;
static const char *trace_role = "PARENT";

static void trace_init(const char *role) {
    const char *env = getenv(TRACE_ENV_VAR);
    if (env == NULL || strcmp(env, "1") != 0) {
        trace_enabled = false;
        return;
    }
    trace_role = role;
    trace_fd = open(TRACE_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (trace_fd == -1) {
        fprintf(stderr, "[trace] 无法打开轨迹文件 %s: %s\n", TRACE_FILE, strerror(errno));
        trace_enabled = false;
        return;
    }
    trace_enabled = true;
}

static void trace_record(const char *action, int number, int retval) {
    if (!trace_enabled || trace_fd == -1) {
        return;
    }

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);

    char buf[256];
    int len = snprintf(buf, sizeof(buf),
                       "%ld.%09ld,%s,%d,%s,%d,%d\n",
                       (long)ts.tv_sec, (long)ts.tv_nsec,
                       trace_role, getpid(),
                       action, number, retval);
    if (len > 0 && (size_t)len < sizeof(buf)) {
        ssize_t written = 0;
        while (written < len) {
            ssize_t w = write(trace_fd, buf + written, (size_t)(len - written));
            if (w <= 0) {
                break;
            }
            written += w;
        }
    }
}

static void trace_close(void) {
    if (trace_fd != -1) {
        close(trace_fd);
        trace_fd = -1;
    }
    trace_enabled = false;
}

static volatile sig_atomic_t parent_from_c1 = 0;
static volatile sig_atomic_t parent_from_c2 = 0;
static volatile sig_atomic_t child1_turn = 0;
static volatile sig_atomic_t child2_turn = 0;
static volatile sig_atomic_t stop_flag = 0;

static void on_parent_from_c1(int signo) {
    (void)signo;
    parent_from_c1 = 1;
}

static void on_parent_from_c2(int signo) {
    (void)signo;
    parent_from_c2 = 1;
}

static void on_child1_turn(int signo) {
    (void)signo;
    child1_turn = 1;
}

static void on_child2_turn(int signo) {
    (void)signo;
    child2_turn = 1;
}

static void on_stop(int signo) {
    (void)signo;
    stop_flag = 1;
}

static void install_handler(int signo, void (*handler)(int)) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    if (sigaction(signo, &sa, NULL) == -1) {
        perror("sigaction");
        exit(EXIT_FAILURE);
    }
}

static void wait_for_flag(volatile sig_atomic_t *flag) {
    while (!*flag && !stop_flag) {
        pause();
    }
}

static void write_int(int fd, int value) {
    ssize_t total = 0;
    while (total < (ssize_t)sizeof(value)) {
        ssize_t n;
        int e;
        do {
            errno = 0;
            n = write(fd, (char *)&value + total, sizeof(value) - (size_t)total);
            e = errno;
        } while (n == -1 && e == EINTR);
        if (n == -1) {
            trace_record("WRITE", value, (int)total);
            errno = e;
            perror("write");
            exit(EXIT_FAILURE);
        }
        if (n == 0) {
            trace_record("WRITE", value, (int)total);
            errno = EIO;
            perror("write");
            exit(EXIT_FAILURE);
        }
        total += n;
    }
    trace_record("WRITE", value, (int)total);
}

static int read_int(int fd, int *value) {
    ssize_t total = 0;
    while (total < (ssize_t)sizeof(*value)) {
        ssize_t n;
        int e;
        do {
            errno = 0;
            n = read(fd, (char *)value + total, sizeof(*value) - (size_t)total);
            e = errno;
        } while (n == -1 && e == EINTR);
        if (n == -1) {
            trace_record("READ", -1, (int)total);
            errno = e;
            perror("read");
            exit(EXIT_FAILURE);
        }
        if (n == 0) {
            if (total == 0) {
                trace_record("READ", -1, 0);
                return 0;
            }
            trace_record("READ", -1, (int)total);
            errno = EIO;
            perror("read");
            exit(EXIT_FAILURE);
        }
        total += n;
    }
    trace_record("READ", *value, (int)total);
    return 1;
}

static void child_loop(const char *name, int read_fd, int write_fd, int max_value,
                       volatile sig_atomic_t *turn_flag, pid_t parent_pid, int notify_sig) {
    (void)max_value;
    trace_record("INIT", 0, 0);
    while (!stop_flag) {
        wait_for_flag(turn_flag);
        if (stop_flag) {
            break;
        }
        *turn_flag = 0;

        int value;
        if (!read_int(read_fd, &value)) {
            break;
        }

        value += 1;
        trace_record("INC", value, 0);
        fprintf(stdout, "[%s] 接收并+1 -> %d\n", name, value);
        fflush(stdout);

        write_int(write_fd, value);
        int kr = kill(parent_pid, notify_sig);
        trace_record("SIGNAL_SEND", value, kr);
    }
    trace_record("STOP", 0, 0);
}

int main(void) {
    trace_init("PARENT");
    trace_record("INIT", 0, 0);

    int max_value;
    fprintf(stdout, "请输入最大常量：");
    fflush(stdout);
    if (scanf("%d", &max_value) != 1) {
        fprintf(stderr, "输入无效，需要整数。\n");
        trace_close();
        return EXIT_FAILURE;
    }

    int pipefd[2];
    if (pipe(pipefd) == -1) {
        perror("pipe");
        trace_close();
        return EXIT_FAILURE;
    }

    install_handler(SIGUSR1, on_parent_from_c1);
    install_handler(SIGUSR2, on_parent_from_c2);
    install_handler(SIGTERM, on_stop);

    pid_t child1 = fork();
    if (child1 < 0) {
        perror("fork child1");
        trace_close();
        return EXIT_FAILURE;
    }

    if (child1 == 0) {
        trace_init("CHILD1");
        install_handler(SIGUSR1, on_child1_turn);
        install_handler(SIGTERM, on_stop);
        kill(getppid(), SIGUSR1);
        trace_record("SIGNAL_SEND", 0, 0);
        child_loop("子进程 1", pipefd[0], pipefd[1], max_value, &child1_turn, getppid(), SIGUSR1);
        close(pipefd[0]);
        close(pipefd[1]);
        trace_close();
        _exit(EXIT_SUCCESS);
    }

    pid_t child2 = fork();
    if (child2 < 0) {
        perror("fork child2");
        kill(child1, SIGTERM);
        waitpid(child1, NULL, 0);
        trace_close();
        return EXIT_FAILURE;
    }

    if (child2 == 0) {
        trace_init("CHILD2");
        install_handler(SIGUSR2, on_child2_turn);
        install_handler(SIGTERM, on_stop);
        kill(getppid(), SIGUSR2);
        trace_record("SIGNAL_SEND", 0, 0);
        child_loop("子进程 2", pipefd[0], pipefd[1], max_value, &child2_turn, getppid(), SIGUSR2);
        close(pipefd[0]);
        close(pipefd[1]);
        trace_close();
        _exit(EXIT_SUCCESS);
    }

    wait_for_flag(&parent_from_c1);
    parent_from_c1 = 0;
    wait_for_flag(&parent_from_c2);
    parent_from_c2 = 0;

    int value = 0;
    fprintf(stdout, "[父进程] 初始值 0，向[子进程 1] 开球\n");
    fflush(stdout);
    trace_record("KICKOFF", value, child1);
    write_int(pipefd[1], value);
    int kr = kill(child1, SIGUSR1);
    trace_record("SIGNAL_SEND", value, kr);

    int expect_child = 1;
    int running = 1;
    while (running && !stop_flag) {
        if (expect_child == 1) {
            wait_for_flag(&parent_from_c1);
            parent_from_c1 = 0;
        } else {
            wait_for_flag(&parent_from_c2);
            parent_from_c2 = 0;
        }

        if (stop_flag) {
            break;
        }

        if (!read_int(pipefd[0], &value)) {
            break;
        }

        if (value > max_value) {
            running = 0;
            break;
        }

        value += 1;
        trace_record("INC", value, 0);
        fprintf(stdout, "[父进程] 接收并+1 -> %d\n", value);
        fflush(stdout);

        if (value > max_value) {
            running = 0;
            break;
        }

        write_int(pipefd[1], value);
        pid_t target_pid;
        int target_sig;
        if (expect_child == 1) {
            target_pid = child2;
            target_sig = SIGUSR2;
            expect_child = 2;
        } else {
            target_pid = child1;
            target_sig = SIGUSR1;
            expect_child = 1;
        }
        kr = kill(target_pid, target_sig);
        trace_record("SIGNAL_SEND", value, kr);
    }

    kill(child1, SIGTERM);
    kill(child2, SIGTERM);

    close(pipefd[0]);
    close(pipefd[1]);

    waitpid(child1, NULL, 0);
    waitpid(child2, NULL, 0);

    trace_record("STOP", max_value, 0);
    fprintf(stdout, "数值已超过最大常量，游戏结束。\n");
    fflush(stdout);

    trace_close();
    return EXIT_SUCCESS;
}
