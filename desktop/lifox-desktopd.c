// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_ARGS 12
#define MAX_COMPONENTS 6

struct component {
	const char *name;
	const char *program;
	char *args[MAX_ARGS];
	pid_t pid;
	unsigned long generation;
	int64_t due_ms;
	int64_t started_ms;
	unsigned int failures;
	bool enabled;
	bool is_bus;
};

static struct component components[MAX_COMPONENTS];
static size_t component_count;
static char run_dir[PATH_MAX];
static char socket_path[PATH_MAX];
static char status_path[PATH_MAX];
static char pid_path[PATH_MAX];
static char log_path[PATH_MAX];
static char lock_path[PATH_MAX];
static int bus_fd = -1;
static int log_fd = -1;
static int lock_fd = -1;
static int signal_pipe[2] = { -1, -1 };
static int respawn_ms = 50;
static bool stopping;
static bool bus_recovery;
static volatile sig_atomic_t terminate_requested;

static int64_t monotonic_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		return 0;
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void log_line(const char *fmt, ...)
{
	va_list ap;
	int fd = log_fd >= 0 ? log_fd : STDERR_FILENO;
	char buf[1024];
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if ((size_t)n >= sizeof(buf))
		n = sizeof(buf) - 1;
	{
		size_t off = 0;

		while (off < (size_t)n) {
			ssize_t written = write(fd, buf + off, (size_t)n - off);

			if (written > 0)
				off += (size_t)written;
			else if (written < 0 && errno == EINTR)
				continue;
			else
				break;
		}
	}
}

static const char *env_or(const char *name, const char *fallback)
{
	const char *value = getenv(name);

	return value && *value ? value : fallback;
}

static int join_path(char *out, size_t size, const char *dir, const char *leaf)
{
	int n = snprintf(out, size, "%s/%s", dir, leaf);

	return n >= 0 && (size_t)n < size ? 0 : -1;
}

static void add_component(const char *name, const char *program, bool is_bus, ...)
{
	struct component *c;
	va_list ap;
	const char *arg;
	int i = 1;

	if (component_count >= MAX_COMPONENTS) {
		fprintf(stderr, "too many components\n");
		exit(2);
	}
	c = &components[component_count++];
	memset(c, 0, sizeof(*c));
	c->name = name;
	c->program = program;
	c->args[0] = (char *)program;
	c->is_bus = is_bus;
	c->enabled = true;
	va_start(ap, is_bus);
	while ((arg = va_arg(ap, const char *)) != NULL) {
		if (i >= MAX_ARGS - 1) {
			fprintf(stderr, "too many arguments for %s\n", name);
			exit(2);
		}
		c->args[i++] = (char *)arg;
	}
	va_end(ap);
	c->args[i] = NULL;
}

static int executable_exists(const char *program)
{
	char *copy, *save = NULL, *dir;
	const char *path;
	int found = 0;

	if (strchr(program, '/'))
		return access(program, X_OK) == 0;
	path = env_or("PATH", "/usr/local/bin:/usr/bin:/bin");
	copy = strdup(path);
	if (!copy)
		return 0;
	for (dir = strtok_r(copy, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
		char candidate[PATH_MAX];

		if (!*dir)
			dir = ".";
		if (!join_path(candidate, sizeof(candidate), dir, program) &&
		    access(candidate, X_OK) == 0) {
			found = 1;
			break;
		}
	}
	free(copy);
	return found;
}

static int write_status(void)
{
	char tmp[PATH_MAX];
	char buf[2048];
	size_t used = 0;
	size_t i;
	int fd, n;

	if (join_path(tmp, sizeof(tmp), run_dir, "status.tmp"))
		return -1;
	n = snprintf(buf, sizeof(buf), "SUPERVISOR %ld\n", (long)getpid());
	if (n < 0 || (size_t)n >= sizeof(buf))
		return -1;
	used = (size_t)n;
	for (i = 0; i < component_count; i++) {
		const struct component *c = &components[i];
		const char *state = stopping ? "stopping" : c->pid > 0 ? "running" : "waiting";

		n = snprintf(buf + used, sizeof(buf) - used,
		             "COMPONENT %s %ld %lu %s\n", c->name,
		             (long)c->pid, c->generation, state);
		if (n < 0 || (size_t)n >= sizeof(buf) - used)
			return -1;
		used += (size_t)n;
	}
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	{
		size_t off = 0;

		while (off < used) {
			ssize_t written = write(fd, buf + off, used - off);

			if (written < 0 && errno == EINTR)
				continue;
			if (written <= 0) {
				close(fd);
				unlink(tmp);
				return -1;
			}
			off += (size_t)written;
		}
	}
	if (fdatasync(fd) || close(fd) || rename(tmp, status_path)) {
		unlink(tmp);
		return -1;
	}
	return 0;
}

static int write_pid_file(void)
{
	char buf[64];
	int fd = open(pid_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	int n;

	if (fd < 0)
		return -1;
	n = snprintf(buf, sizeof(buf), "%ld\n", (long)getpid());
	if (n <= 0 || write(fd, buf, (size_t)n) != n) {
		close(fd);
		return -1;
	}
	return close(fd);
}

static void on_signal(int sig)
{
	char value = sig == SIGCHLD ? 'C' : 'T';

	if (sig != SIGCHLD)
		terminate_requested = 1;

	if (signal_pipe[1] >= 0) {
		ssize_t ignored = write(signal_pipe[1], &value, 1);

		(void)ignored;
	}
}

static int install_signals(void)
{
	struct sigaction sa;

	if (pipe2(signal_pipe, O_CLOEXEC | O_NONBLOCK))
		return -1;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGCHLD, &sa, NULL) || sigaction(SIGTERM, &sa, NULL) ||
	    sigaction(SIGINT, &sa, NULL) || sigaction(SIGHUP, &sa, NULL))
		return -1;
	signal(SIGPIPE, SIG_IGN);
	return 0;
}

static int create_bus_socket(void)
{
	struct sockaddr_un addr;
	struct stat st;
	int probe;

	if (strlen(socket_path) >= sizeof(addr.sun_path)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	if (lstat(socket_path, &st) == 0) {
		if (!S_ISSOCK(st.st_mode)) {
			errno = EEXIST;
			return -1;
		}
		probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (probe < 0)
			return -1;
		memset(&addr, 0, sizeof(addr));
		addr.sun_family = AF_UNIX;
		strcpy(addr.sun_path, socket_path);
		if (connect(probe, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
			close(probe);
			errno = EADDRINUSE;
			return -1;
		}
		close(probe);
		if (errno != ECONNREFUSED && errno != ENOENT)
			return -1;
		if (unlink(socket_path))
			return -1;
	} else if (errno != ENOENT) {
		return -1;
	}
	bus_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (bus_fd < 0)
		return -1;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	strcpy(addr.sun_path, socket_path);
	if (bind(bus_fd, (struct sockaddr *)&addr, sizeof(addr)) || listen(bus_fd, 64) ||
	    chmod(socket_path, 0600))
		return -1;
	return 0;
}

static pid_t spawn_component(struct component *c)
{
	pid_t parent_pid = getpid();
	pid_t pid = fork();

	if (pid < 0) {
		log_line("fork failed %s: %s\n", c->name, strerror(errno));
		c->due_ms = monotonic_ms() + respawn_ms;
		return -1;
	}
	if (pid == 0) {
		char value[64];

		if (setsid() < 0 || prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 ||
		    getppid() != parent_pid)
			_exit(126);
		if (log_fd >= 0) {
			(void)dup2(log_fd, STDOUT_FILENO);
			(void)dup2(log_fd, STDERR_FILENO);
		}
		if (c->is_bus) {
			if (bus_fd != 3 && dup2(bus_fd, 3) < 0)
				_exit(126);
			if (fcntl(3, F_SETFD, 0) < 0)
				_exit(126);
			snprintf(value, sizeof(value), "%ld", (long)getpid());
			if (setenv("LISTEN_PID", value, 1) || setenv("LISTEN_FDS", "1", 1))
				_exit(126);
		} else {
			if (bus_fd >= 0)
				close(bus_fd);
			(void)unsetenv("LISTEN_PID");
			(void)unsetenv("LISTEN_FDS");
			(void)unsetenv("LISTEN_FDNAMES");
		}
		execvp(c->program, c->args);
		dprintf(STDERR_FILENO, "%s: exec %s failed: %s\n",
		        c->name, c->program, strerror(errno));
		_exit(127);
	}
	c->pid = pid;
	c->generation++;
	c->due_ms = 0;
	c->started_ms = monotonic_ms();
	if (c->is_bus)
		bus_recovery = false;
	log_line("START %s pid=%ld generation=%lu\n", c->name, (long)pid, c->generation);
	(void)write_status();
	return pid;
}

static struct component *find_component(pid_t pid)
{
	size_t i;

	for (i = 0; i < component_count; i++)
		if (components[i].enabled && components[i].pid == pid)
			return &components[i];
	return NULL;
}

static void kill_group(pid_t pid, int sig)
{
	if (pid > 0)
		(void)kill(-pid, sig);
}

static void reap_children(void)
{
	bool bus_died = false;
	int status;
	pid_t pid;
	size_t i;

	while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
		struct component *c = find_component(pid);

		if (!c)
			continue;
		c->pid = 0;
		kill_group(pid, SIGKILL);
		if (!stopping) {
			int64_t now = monotonic_ms();
			unsigned int shift;

			if (now - c->started_ms >= 5000)
				c->failures = 0;
			shift = c->failures < 4 ? c->failures : 4;
			c->due_ms = now + (respawn_ms << shift) +
			            (!c->is_bus && bus_recovery ? 100 : 0);
			if (c->failures < 4)
				c->failures++;
		}
		if (WIFEXITED(status))
			log_line("EXIT %s pid=%ld status=%d\n", c->name, (long)pid,
			         WEXITSTATUS(status));
		else if (WIFSIGNALED(status))
			log_line("EXIT %s pid=%ld signal=%d\n", c->name, (long)pid,
			         WTERMSIG(status));
		if (c->is_bus && !stopping)
			bus_died = true;
	}
	if (bus_died) {
		int64_t bus_due = components[0].due_ms;

		if (bus_due <= 0)
			bus_due = monotonic_ms() + respawn_ms;
		bus_recovery = true;
		log_line("BUS_RESTART: coordinated session rebuild\n");
		for (i = 0; i < component_count; i++) {
			struct component *c = &components[i];

			if (!c->enabled)
				continue;
			if (c->is_bus) {
				if (c->pid == 0)
					c->due_ms = bus_due;
				continue;
			}
			if (c->pid > 0) {
				log_line("BUS_DEPENDENT_KILL %s pid=%ld\n", c->name, (long)c->pid);
				kill_group(c->pid, SIGKILL);
			} else if (c->due_ms < bus_due + 100) {
				c->due_ms = bus_due + 100;
			}
		}
	}
	(void)write_status();
}

static void start_due_components(void)
{
	int64_t now = monotonic_ms();
	size_t i;

	for (i = 0; i < component_count; i++) {
		struct component *c = &components[i];

		if (c->pid > 0 && c->failures && now - c->started_ms >= 5000)
			c->failures = 0;
		if (c->enabled && c->pid == 0 && c->due_ms && now >= c->due_ms)
			(void)spawn_component(c);
	}
}

static int next_timeout(void)
{
	int64_t now = monotonic_ms();
	int64_t best = -1;
	size_t i;

	for (i = 0; i < component_count; i++) {
		const struct component *c = &components[i];

		if (!c->enabled || c->pid != 0 || !c->due_ms)
			continue;
		if (c->due_ms <= now)
			return 0;
		if (best < 0 || c->due_ms < best)
			best = c->due_ms;
	}
	if (best < 0)
		return -1;
	return best - now > 1000 ? 1000 : (int)(best - now);
}

static int drain_signals(void)
{
	char buf[128];
	int terminate = 0;
	ssize_t n;

	while ((n = read(signal_pipe[0], buf, sizeof(buf))) > 0) {
		ssize_t i;

		for (i = 0; i < n; i++)
			if (buf[i] == 'T')
				terminate = 1;
	}
	return terminate || terminate_requested;
}

static void shutdown_children(void)
{
	int64_t deadline;
	size_t i;
	bool alive;

	for (i = 0; i < component_count; i++)
		if (components[i].pid > 0)
			kill_group(components[i].pid, SIGTERM);
	deadline = monotonic_ms() + 1000;
	for (;;) {
		alive = false;
		for (i = 0; i < component_count; i++)
			if (components[i].pid > 0)
				alive = true;
		if (!alive || monotonic_ms() >= deadline)
			break;
		reap_children();
		{
			struct timespec delay = { .tv_nsec = 10 * 1000 * 1000 };

			nanosleep(&delay, NULL);
		}
	}
	for (i = 0; i < component_count; i++) {
		struct component *c = &components[i];

		if (c->pid > 0) {
			kill_group(c->pid, SIGKILL);
			while (waitpid(c->pid, NULL, 0) < 0 && errno == EINTR)
				;
			c->pid = 0;
		}
	}
	(void)write_status();
}

static int parse_respawn(void)
{
	const char *value = getenv("LIFOX_RESPAWN_MS");
	char *end;
	long parsed;

	if (!value || !*value)
		return 0;
	errno = 0;
	parsed = strtol(value, &end, 10);
	if (errno || *end || parsed < 0 || parsed > 1000)
		return -1;
	respawn_ms = (int)parsed;
	return 0;
}

static int setup_paths(const char *socket_override)
{
	const char *dir = env_or("LIFOX_RUN_DIR", "/run/lifox");
	size_t len;

	if (snprintf(run_dir, sizeof(run_dir), "%s", dir) >= (int)sizeof(run_dir))
		return -1;
	len = strlen(run_dir);
	while (len > 1 && run_dir[len - 1] == '/')
		run_dir[--len] = 0;
	if (join_path(status_path, sizeof(status_path), run_dir, "status") ||
	    join_path(pid_path, sizeof(pid_path), run_dir, "supervisor.pid") ||
	    join_path(log_path, sizeof(log_path), run_dir, "supervisor.log") ||
	    join_path(lock_path, sizeof(lock_path), run_dir, "lock"))
		return -1;
	if (socket_override) {
		if (snprintf(socket_path, sizeof(socket_path), "%s", socket_override) >=
		    (int)sizeof(socket_path))
			return -1;
	} else if (join_path(socket_path, sizeof(socket_path), run_dir, "bus")) {
		return -1;
	}
	if (strncmp(socket_path, run_dir, strlen(run_dir)) ||
	    socket_path[strlen(run_dir)] != '/') {
		errno = EINVAL;
		return -1;
	}
	return 0;
}

static int setup_run_dir(void)
{
	struct stat st;

	if (mkdir(run_dir, 0700) && errno != EEXIST)
		return -1;
	if (stat(run_dir, &st) || !S_ISDIR(st.st_mode))
		return -1;
	if (chmod(run_dir, 0700))
		return -1;
	lock_fd = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (lock_fd < 0)
		return -1;
	if (flock(lock_fd, LOCK_EX | LOCK_NB)) {
		errno = EALREADY;
		return -1;
	}
	log_fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
	if (log_fd < 0)
		return -1;
	return 0;
}

int main(int argc, char **argv)
{
	bool bus_only = false, with_lightdm = false, check_only = false;
	const char *socket_override = getenv("LIFOX_BUS_SOCKET");
	char address[PATH_MAX + 16];
	size_t i;
	int exit_code = 0;
	int argi;

	for (argi = 1; argi < argc; argi++) {
		if (!strcmp(argv[argi], "--bus-only"))
			bus_only = true;
		else if (!strcmp(argv[argi], "--with-lightdm"))
			with_lightdm = true;
		else if (!strcmp(argv[argi], "--check"))
			check_only = true;
		else {
			fprintf(stderr, "usage: %s [--bus-only] [--with-lightdm] [--check]\n", argv[0]);
			return 2;
		}
	}
	if (with_lightdm)
		bus_only = true;
	if (parse_respawn() || setup_paths(socket_override)) {
		fprintf(stderr, "invalid Lifox runtime paths or respawn setting\n");
		return 2;
	}

	add_component("bus", env_or("LIFOX_DBUS_DAEMON", "dbus-daemon"), true,
	              "--session", "--nofork", "--address=systemd:", "--nopidfile",
	              "--nosyslog", "--print-address=1", NULL);
	if (!bus_only) {
		add_component("xfsettingsd", env_or("LIFOX_XFSETTINGSD", "xfsettingsd"), false,
		              "--disable-wm-check", "--sm-client-disable", NULL);
		add_component("xfwm4", env_or("LIFOX_XFWM4", "xfwm4"), false,
		              "--replace", "--compositor=off", "--sm-client-disable", NULL);
		add_component("xfce4-panel", env_or("LIFOX_PANEL", "xfce4-panel"), false,
		              "--disable-wm-check", "--sm-client-disable", NULL);
		add_component("xfdesktop", env_or("LIFOX_XFDESKTOP", "xfdesktop"), false,
		              "--disable-wm-check", "--sm-client-disable", NULL);
	}
	if (with_lightdm) {
		static char pid_arg[PATH_MAX + 16];
		static char log_arg[PATH_MAX + 16];
		static char run_arg[PATH_MAX + 16];
		static char cache_arg[PATH_MAX + 16];
		static char config_arg[PATH_MAX + 16];
		const char *config = getenv("LIFOX_LIGHTDM_CONFIG");
		char path[PATH_MAX];

		if (join_path(path, sizeof(path), run_dir, "lightdm.pid") ||
		    snprintf(pid_arg, sizeof(pid_arg), "--pid-file=%s", path) >= (int)sizeof(pid_arg) ||
		    join_path(path, sizeof(path), run_dir, "lightdm-log") ||
		    snprintf(log_arg, sizeof(log_arg), "--log-dir=%s", path) >= (int)sizeof(log_arg) ||
		    join_path(path, sizeof(path), run_dir, "lightdm-run") ||
		    snprintf(run_arg, sizeof(run_arg), "--run-dir=%s", path) >= (int)sizeof(run_arg) ||
		    join_path(path, sizeof(path), run_dir, "lightdm-cache") ||
		    snprintf(cache_arg, sizeof(cache_arg), "--cache-dir=%s", path) >= (int)sizeof(cache_arg))
			return 2;
		add_component("lightdm", env_or("LIFOX_LIGHTDM", "lightdm"), false,
		              "--debug", pid_arg, log_arg, run_arg, cache_arg,
		              config && *config ? config_arg : NULL, NULL);
		if (config && *config) {
			if (snprintf(config_arg, sizeof(config_arg), "--config=%s", config) >=
			    (int)sizeof(config_arg))
				return 2;
			components[component_count - 1].args[6] = config_arg;
			components[component_count - 1].args[7] = NULL;
		}
	}

	for (i = 0; i < component_count; i++) {
		if (!executable_exists(components[i].program)) {
			fprintf(stderr, "missing executable: %s (%s)\n",
			        components[i].name, components[i].program);
			exit_code = 1;
		}
	}
	if (check_only)
		return exit_code;
	if (exit_code)
		return exit_code;
	if (!bus_only && !env_or("DISPLAY", "")[0]) {
		fprintf(stderr, "DISPLAY is required for directly supervised XFCE components\n");
		return 2;
	}
	if (setup_run_dir()) {
		fprintf(stderr, "cannot prepare %s: %s\n", run_dir, strerror(errno));
		return 1;
	}
	if (with_lightdm) {
		char path[PATH_MAX];
		const char *leaf[] = { "lightdm-log", "lightdm-run", "lightdm-cache" };

		for (i = 0; i < 3; i++) {
			if (join_path(path, sizeof(path), run_dir, leaf[i]) ||
			    (mkdir(path, 0750) && errno != EEXIST)) {
				log_line("cannot create LightDM directory: %s\n", strerror(errno));
				return 1;
			}
		}
	}
	if (create_bus_socket() || install_signals()) {
		log_line("cannot initialize supervisor: %s\n", strerror(errno));
		return 1;
	}
	{
		int n = snprintf(address, sizeof(address), "unix:path=%s", socket_path);

		if (n < 0 || (size_t)n >= sizeof(address) ||
		    setenv("DBUS_SESSION_BUS_ADDRESS", address, 1) ||
		    setenv("XDG_RUNTIME_DIR", run_dir, 1) || setenv("NO_AT_BRIDGE", "1", 1))
			return 1;
	}
	if (with_lightdm && !getenv("DBUS_SYSTEM_BUS_ADDRESS") &&
	    setenv("DBUS_SYSTEM_BUS_ADDRESS", address, 1))
		return 1;
	if (write_pid_file() || write_status())
		return 1;
	log_line("SUPERVISOR pid=%ld socket=%s respawn_ms=%d\n",
	         (long)getpid(), socket_path, respawn_ms);
	for (i = 0; i < component_count; i++) {
		if (components[i].is_bus)
			(void)spawn_component(&components[i]);
		else
			components[i].due_ms = monotonic_ms() + 100;
	}

	while (!stopping && !terminate_requested) {
		struct pollfd pfd = { .fd = signal_pipe[0], .events = POLLIN };
		int rc;

		start_due_components();
		rc = poll(&pfd, 1, next_timeout());
		if (rc < 0 && errno != EINTR) {
			log_line("poll failed: %s\n", strerror(errno));
			exit_code = 1;
			stopping = true;
		}
		if (rc > 0 && (pfd.revents & (POLLIN | POLLERR | POLLHUP))) {
			if (drain_signals())
				stopping = true;
			reap_children();
		}
	}
	log_line("STOP supervisor\n");
	shutdown_children();
	close(bus_fd);
	unlink(socket_path);
	unlink(pid_path);
	close(log_fd);
	close(lock_fd);
	return exit_code;
}
