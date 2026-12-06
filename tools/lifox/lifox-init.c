// SPDX-License-Identifier: GPL-2.0
/*
 * lifox-init - one process that is both the service supervisor and the
 * message bus.
 *
 * Merging the two removes a whole class of failure: there is no separate
 * broker that can be killed, no socket activation race, and a service that
 * exits is handled by the same loop that owns the bus, so the restart decision
 * is made with the same view of the system that the clients see.
 *
 * Protocol, one line per request over a unix stream socket:
 *   PING | LIST | QUIT
 *   START <name> <cmd> [args...]     (max 4 words)
 *   STOP <name>
 *   STATUS <name>
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_SVC		32
#define MAX_ARGS	4
#define MAX_RESTARTS	3
#define ARG_LEN		128

enum { ST_STOPPED = 0, ST_RUNNING = 1, ST_FAILED = 2 };

struct svc {
	char	name[32];
	char	argv[MAX_ARGS][ARG_LEN];
	int	argc;
	pid_t	pid;
	int	restarts;
	int	state;
};

static struct svc svcs[MAX_SVC];
static volatile sig_atomic_t reaped;
static const char *socket_path = "/run/lifox/bus";

static void on_sigchld(int sig)
{
	(void)sig;
	reaped = 1;
}

static struct svc *find(const char *name)
{
	int i;

	for (i = 0; i < MAX_SVC; i++)
		if (svcs[i].name[0] && !strcmp(svcs[i].name, name))
			return &svcs[i];
	return NULL;
}

static struct svc *alloc_slot(void)
{
	int i;

	for (i = 0; i < MAX_SVC; i++)
		if (!svcs[i].name[0])
			return &svcs[i];
	return NULL;
}

static int spawn(struct svc *s)
{
	pid_t pid;
	char *argv[MAX_ARGS + 1];
	int i;

	for (i = 0; i < s->argc; i++)
		argv[i] = s->argv[i];
	argv[s->argc] = NULL;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		setsid();
		execvp(argv[0], argv);
		_exit(127);
	}
	s->pid = pid;
	s->state = ST_RUNNING;
	return 0;
}

static void reap(void)
{
	int status;
	pid_t pid;

	while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
		struct svc *s = NULL;
		int i;

		for (i = 0; i < MAX_SVC; i++)
			if (svcs[i].pid == pid)
				s = &svcs[i];
		if (!s)
			continue;
		s->pid = 0;
		if (s->state != ST_RUNNING)
			continue;
		if (s->restarts < MAX_RESTARTS) {
			s->restarts++;
			if (spawn(s) < 0)
				s->state = ST_FAILED;
		} else {
			s->state = ST_FAILED;
		}
	}
}

static void send_line(int fd, const char *text)
{
	size_t n = strlen(text);

	if (write(fd, text, n) != (ssize_t)n) {
		/* the client went away; nothing to report */
	}
}

static void handle(int fd, char *line)
{
	char *cmd, *arg, *save = NULL;

	cmd = strtok_r(line, " \t\r\n", &save);
	if (!cmd)
		return;

	if (!strcmp(cmd, "PING")) {
		send_line(fd, "PONG\n");
	} else if (!strcmp(cmd, "QUIT")) {
		int i;

		for (i = 0; i < MAX_SVC; i++)
			if (svcs[i].pid > 0)
				kill(svcs[i].pid, SIGTERM);
		send_line(fd, "BYE\n");
		close(fd);
		unlink(socket_path);
		_exit(0);
	} else if (!strcmp(cmd, "LIST")) {
		char out[2048];
		int i, len = 0;

		for (i = 0; i < MAX_SVC; i++) {
			if (!svcs[i].name[0])
				continue;
			len += snprintf(out + len, sizeof(out) - len, "%s %s %d %d\n",
					svcs[i].name,
					svcs[i].state == ST_RUNNING ? "running" :
					svcs[i].state == ST_FAILED ? "failed" : "stopped",
					(int)svcs[i].pid, svcs[i].restarts);
			if (len > (int)sizeof(out) - 80)
				break;
		}
		send_line(fd, out);
	} else if (!strcmp(cmd, "START")) {
		struct svc *s;

		arg = strtok_r(NULL, " \t\r\n", &save);
		if (!arg) {
			send_line(fd, "ERR missing name\n");
			return;
		}
		if (strlen(arg) >= sizeof(s->name)) {
			send_line(fd, "ERR name too long\n");
			return;
		}
		s = find(arg);
		if (!s)
			s = alloc_slot();
		if (!s) {
			send_line(fd, "ERR table full\n");
			return;
		}
		memset(s, 0, sizeof(*s));
		snprintf(s->name, sizeof(s->name), "%s", arg);
		s->argc = 0;
		while ((arg = strtok_r(NULL, " \t\r\n", &save)) != NULL &&
		       s->argc < MAX_ARGS) {
			snprintf(s->argv[s->argc], ARG_LEN, "%s", arg);
			s->argc++;
		}
		if (s->argc == 0) {
			s->name[0] = 0;
			send_line(fd, "ERR missing command\n");
			return;
		}
		if (spawn(s) < 0) {
			s->state = ST_FAILED;
			send_line(fd, "ERR fork failed\n");
			return;
		}
		{
			char out[64];

			snprintf(out, sizeof(out), "OK %d\n", (int)s->pid);
			send_line(fd, out);
		}
	} else if (!strcmp(cmd, "STOP")) {
		struct svc *s;

		arg = strtok_r(NULL, " \t\r\n", &save);
		s = arg ? find(arg) : NULL;
		if (!s) {
			send_line(fd, "ERR unknown service\n");
			return;
		}
		if (s->pid > 0) {
			kill(s->pid, SIGTERM);
			s->state = ST_STOPPED;
			send_line(fd, "OK\n");
		} else {
			s->state = ST_STOPPED;
			send_line(fd, "OK stopped already\n");
		}
	} else if (!strcmp(cmd, "STATUS")) {
		struct svc *s;
		char out[128];

		arg = strtok_r(NULL, " \t\r\n", &save);
		s = arg ? find(arg) : NULL;
		if (!s) {
			send_line(fd, "ERR unknown service\n");
			return;
		}
		snprintf(out, sizeof(out), "%s pid=%d restarts=%d\n",
			 s->state == ST_RUNNING ? "RUNNING" :
			 s->state == ST_FAILED ? "FAILED" : "STOPPED",
			 (int)s->pid, s->restarts);
		send_line(fd, out);
	} else {
		send_line(fd, "ERR unknown command\n");
	}
}

int main(int argc, char **argv)
{
	struct sockaddr_un addr;
	struct sigaction sa;
	int sock, i, foreground = 0;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--socket") && i + 1 < argc)
			socket_path = argv[++i];
		else if (!strcmp(argv[i], "--foreground"))
			foreground = 1;
	}

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sigchld;
	sigaction(SIGCHLD, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	sock = socket(AF_UNIX, SOCK_STREAM, 0);
	if (sock < 0) {
		perror("socket");
		return 1;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
	unlink(socket_path);
	if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("bind");
		return 1;
	}
	if (listen(sock, 16) < 0) {
		perror("listen");
		return 1;
	}
	chmod(socket_path, 0666);

	if (!foreground) {
		pid_t pid = fork();

		if (pid < 0) {
			perror("fork");
			return 1;
		}
		if (pid > 0) {
			printf("%d\n", (int)pid);
			return 0;
		}
		setsid();
	}

	for (;;) {
		struct pollfd pfd = { .fd = sock, .events = POLLIN };
		int n = poll(&pfd, 1, 500);

		if (reaped) {
			reaped = 0;
			reap();
		}
		if (n <= 0)
			continue;

		int c = accept(sock, NULL, NULL);

		if (c < 0)
			continue;
		{
			char buf[512];
			ssize_t got = read(c, buf, sizeof(buf) - 1);

			if (got > 0) {
				buf[got] = '\0';
				handle(c, buf);
			}
		}
		close(c);
	}
}
