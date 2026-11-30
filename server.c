#define FD_SET_MAX(fd, set, maxfd) do { \
		FD_SET(fd, set);        \
		if (fd > maxfd)         \
			maxfd = fd;     \
	} while (0)

static Client *client_malloc(int socket) {
	Client *c = calloc(1, sizeof(Client));
	if (!c)
		return NULL;
	c->socket = socket;
	return c;
}

static void client_free(Client *c) {
	if (c && c->socket > 0)
		close(c->socket);
	free(c);
}

static void server_sink_client() {
	if (!server.clients || !server.clients->next)
		return;
	Client *target = server.clients;
	server.clients = target->next;
	Client *dst = server.clients;
	while (dst->next)
		dst = dst->next;
	target->next = NULL;
	dst->next = target;
}

static void server_focus_client(Client *target) {
	if (!server.clients || target == server.clients)
		return;
	/* Find and remove target from list */
	for (Client **prev = &server.clients; *prev; prev = &(*prev)->next) {
		if (*prev == target) {
			*prev = target->next;
			break;
		}
	}
	/* Insert at front */
	target->next = server.clients;
	server.clients = target;
}

static void server_mark_socket_exec(bool exec, bool usr) {
	struct stat sb;
	if (stat(sockaddr.sun_path, &sb) == -1)
		return;
	mode_t mode = sb.st_mode;
	mode_t flag = usr ? S_IXUSR : S_IXGRP;
	if (exec)
		mode |= flag;
	else
		mode &= ~flag;
	chmod(sockaddr.sun_path, mode);
}

static int server_create_socket(const char *name) {
	if (!set_socket_name(&sockaddr, name))
		return -1;
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd == -1)
		return -1;
	socklen_t socklen = offsetof(struct sockaddr_un, sun_path) + strlen(sockaddr.sun_path) + 1;
	mode_t mask = umask(S_IXUSR|S_IRWXG|S_IRWXO);
	int r = bind(fd, (struct sockaddr*)&sockaddr, socklen);
	umask(mask);

	if (r == -1) {
		close(fd);
		return -1;
	}

	if (listen(fd, 5) == -1) {
		unlink(sockaddr.sun_path);
		close(fd);
		return -1;
	}

	return fd;
}

static int server_set_socket_non_blocking(int sock) {
	int flags;
	if ((flags = fcntl(sock, F_GETFL, 0)) == -1)
		flags = 0;
    	return fcntl(sock, F_SETFL, flags | O_NONBLOCK);
}

static bool server_read_pty(Packet *pkt) {
	pkt->type = MSG_CONTENT;
	ssize_t len = read(server.pty, pkt->u.msg, sizeof(pkt->u.msg));
	if (len > 0)
		pkt->len = len;
	else if (len == 0)
		server.running = false;
	else if (len == -1 && errno != EAGAIN && errno != EINTR && errno != EWOULDBLOCK)
		server.running = false;
	print_packet("server-read-pty:", pkt);
	return len > 0;
}

static bool server_write_pty(Packet *pkt) {
	print_packet("server-write-pty:", pkt);
	size_t size = pkt->len;
	if (write_all(server.pty, pkt->u.msg, size) == size)
		return true;
	debug("FAILED\n");
	server.running = false;
	return false;
}

static bool server_recv_packet(Client *c, Packet *pkt) {
	if (recv_packet(c->socket, pkt)) {
		print_packet("server-recv:", pkt);
		return true;
	}
	debug("server-recv: FAILED\n");
	c->state = STATE_DISCONNECTED;
	return false;
}

static bool server_send_packet(Client *c, Packet *pkt) {
	print_packet("server-send:", pkt);
	if (send_packet(c->socket, pkt))
		return true;
	debug("FAILED\n");
	c->state = STATE_DISCONNECTED;
	return false;
}

static void server_winch(void) {
	pid_t pgrp = tcgetpgrp(server.pty);
	if (pgrp > 0)
		kill(-pgrp, SIGWINCH);
}

#include "reflow.c"

static void server_pty_died_handler(int sig) {
	int errsv = errno;
	pid_t pid;

	while ((pid = waitpid(-1, &server.exit_status, WNOHANG)) != 0) {
		if (pid == -1)
			break;
		if (server.restarting)
			break;
		server.exit_status = WEXITSTATUS(server.exit_status);
		server_mark_socket_exec(true, false);
	}

	if (!server.restarting)
		debug("server pty died: %d\n", server.exit_status);
	errno = errsv;
}

static void server_restart_process(void) {
	if (!server.argv) {
		debug("server-restart: no argv stored\n");
		return;
	}

	server.restarting = 1;

	/* send SIGTERM to the child process group */
	kill(-server.pid, SIGTERM);

	/* brief wait for graceful shutdown */
	int status;
	pid_t pid;
	struct timespec ts = { .tv_sec = 0, .tv_nsec = 100000000 }; /* 100ms */
	nanosleep(&ts, NULL);

	pid = waitpid(server.pid, &status, WNOHANG);
	if (pid == 0) {
		/* still alive, force kill */
		kill(-server.pid, SIGKILL);
		waitpid(server.pid, &status, 0);
	}

	/* close old pty */
	close(server.pty);

	/* fork new child process with new pty */
	pid = forkpty(&server.pty, NULL, &server.term, &server.winsize);
	switch (pid) {
	case 0: /* child */
		close(server.socket);
		for (Client *c = server.clients; c; c = c->next)
			close(c->socket);
		signal(SIGPIPE, SIG_DFL);
		signal(SIGHUP, SIG_DFL);
		if (server.cwd[0])
			chdir(server.cwd);
		execvp(server.argv[0], server.argv);
		_exit(EXIT_FAILURE);
		break;
	case -1: /* forkpty failed */
		debug("server-restart: forkpty failed: %s\n", strerror(errno));
		server.running = false;
		server.restarting = 0;
		return;
	default: /* parent = server */
		server.pid = pid;
		server.exit_status = -1;
		server.running = true;
		server.read_pty = true;
		server.restarting = 0;
		{
			pid_t pgrp = tcgetpgrp(server.pty);
			if (pgrp > 0)
				kill(-pgrp, SIGWINCH);
		}
		debug("server-restart: new pid %d\n", (int)server.pid);
		break;
	}
}

static void server_sigterm_handler(int sig) {
	exit(EXIT_FAILURE); /* invoke atexit handler */
}

static Client *server_accept_client(void) {
	int newfd = accept(server.socket, NULL, NULL);
	if (newfd == -1 || server_set_socket_non_blocking(newfd) == -1)
		goto error;
	Client *c = client_malloc(newfd);
	if (!c)
		goto error;
	if (!server.clients)
		server_mark_socket_exec(true, true);
	c->socket = newfd;
	c->state = STATE_CONNECTED;
	c->next = server.clients;
	server.clients = c;
	server.read_pty = true;

	Packet pkt = {
		.type = MSG_PID,
		.len = sizeof pkt.u.l,
		.u.l = getpid(),
	};
	server_send_packet(c, &pkt);

	return c;
error:
	if (newfd != -1)
		close(newfd);
	return NULL;
}

static void server_sigusr1_handler(int sig) {
	int socket = server_create_socket(server.session_name);
	if (socket != -1) {
		if (server.socket)
			close(server.socket);
		server.socket = socket;
	}
}

static void server_atexit_handler(void) {
	unlink(sockaddr.sun_path);
}

static void server_mainloop(void) {
	atexit(server_atexit_handler);
	fd_set new_readfds, new_writefds;
	FD_ZERO(&new_readfds);
	FD_ZERO(&new_writefds);
	FD_SET(server.socket, &new_readfds);
	int new_fdmax = server.socket;
	bool exit_packet_delivered = false;

	if (server.read_pty)
		FD_SET_MAX(server.pty, &new_readfds, new_fdmax);

	while (server.clients || !exit_packet_delivered) {
		int fdmax = new_fdmax;
		fd_set readfds = new_readfds;
		fd_set writefds = new_writefds;
		fd_set readfds_all = new_readfds, writefds_all = new_writefds;
		int fdmax_all = new_fdmax;
		FD_SET_MAX(server.socket, &readfds, fdmax);

		struct timeval tv;
		int ready = select(fdmax+1, &readfds, &writefds, NULL, reflow_timeout(&tv));
		if (ready == -1) {
			if (errno == EINTR)
				continue;
			die("server-mainloop");
		}
		if (ready == 0) {
			/* timed out: only a repaint step is due */
			reflow_tick();
			new_readfds = readfds_all;
			new_writefds = writefds_all;
			new_fdmax = fdmax_all;
			continue;
		}

		FD_ZERO(&new_readfds);
		FD_ZERO(&new_writefds);
		new_fdmax = server.socket;

		bool pty_data = false;

		Packet server_packet, client_packet;

		if (FD_ISSET(server.socket, &readfds))
			server_accept_client();

		if (FD_ISSET(server.pty, &readfds))
			pty_data = server_read_pty(&server_packet);
		if (pty_data && reflow_output(server_packet.u.msg, server_packet.len))
			pty_data = false;

		for (Client **prev_next = &server.clients, *c = server.clients; c;) {
			if (FD_ISSET(c->socket, &readfds) && server_recv_packet(c, &client_packet)) {
				switch (client_packet.type) {
				case MSG_CONTENT:
					server_write_pty(&client_packet);
					break;
				case MSG_ATTACH:
					c->flags = client_packet.u.i;
					if (c->flags & CLIENT_LOWPRIORITY)
						server_sink_client();
					break;
				case MSG_RESIZE:
					c->state = STATE_ATTACHED;
					if (!(c->flags & CLIENT_READONLY) && c == server.clients) {
						debug("server-ioct: TIOCSWINSZ\n");
						unsigned short old_cols = server.winsize.ws_col;
						struct winsize ws = { 0 };
						ws.ws_row = client_packet.u.ws.rows;
						ws.ws_col = client_packet.u.ws.cols;
						ioctl(server.pty, TIOCSWINSZ, &ws);
						server.winsize.ws_row = client_packet.u.ws.rows;
						server.winsize.ws_col = client_packet.u.ws.cols;
						reflow_resized(old_cols, ws.ws_col);
					}
					server_winch();
					break;
				case MSG_RESTART:
					server_restart_process();
					break;
				case MSG_REFLOW:
					reflow_requested();
					break;
				case MSG_EXIT:
					exit_packet_delivered = true;
					/* fall through */
				case MSG_DETACH:
					c->state = STATE_DISCONNECTED;
					break;
				case MSG_FOCUS:
					server_focus_client(c);
					/* Request resize from the now-primary client */
					{
						Packet resize_pkt = {
							.type = MSG_RESIZE,
							.len = 0,
						};
						server_send_packet(c, &resize_pkt);
					}
					break;
				default: /* ignore package */
					break;
				}
			}

			if (c->state == STATE_DISCONNECTED) {
				bool first = (c == server.clients);
				Client *t = c->next;
				client_free(c);
				*prev_next = c = t;
				if (first && server.clients) {
					Packet pkt = {
						.type = MSG_RESIZE,
						.len = 0,
					};
					server_send_packet(server.clients, &pkt);
				} else if (!server.clients) {
					server_mark_socket_exec(false, true);
				}
				continue;
			}

			FD_SET_MAX(c->socket, &new_readfds, new_fdmax);

			if (pty_data)
				server_send_packet(c, &server_packet);
			if (!server.running) {
				if (server.exit_status != -1) {
					Packet pkt = {
						.type = MSG_EXIT,
						.u.i = server.exit_status,
						.len = sizeof(pkt.u.i),
					};
					if (!server_send_packet(c, &pkt))
						FD_SET_MAX(c->socket, &new_writefds, new_fdmax);
				} else {
					FD_SET_MAX(c->socket, &new_writefds, new_fdmax);
				}
			}
			prev_next = &c->next;
			c = c->next;
		}

		if (server.running && server.read_pty)
			FD_SET_MAX(server.pty, &new_readfds, new_fdmax);

		reflow_tick();
	}

	exit(EXIT_SUCCESS);
}
