/*
 * portals-compositor: start-up, the Wayland globals we offer, the programs we
 * start (the Portals shell, a terminal as fallback, autostart lines) and a
 * clean shutdown.
 *
 *   portals-compositor [--config FILE] [--control SOCKET] [--no-autostart]
 *   portals-compositor msg COMMAND...      (talk to --control SOCKET)
 *   portals-compositor config set KEY VALUE  (~/.config/portals/compositor.conf;
 *       the running compositor re-reads night light, idle and lock settings)
 *
 * If the compositor exits or crashes, the session ends and the sign-in
 * screen comes back; messages go to stderr (the journal in a session).
 */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wlr/backend.h>
#include <wlr/backend/session.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_export_dmabuf_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_xdg_foreign_registry.h>
#include <wlr/types/wlr_xdg_foreign_v1.h>
#include <wlr/types/wlr_xdg_foreign_v2.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/util/log.h>
#include "server.h"

#ifndef PC_VERSION
#define PC_VERSION "0.1"
#endif

long pc_monotonic_seconds(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

/* Run a shell command in its own session (so it outlives nothing it
 * shouldn't, and we can end the whole group on exit). */
pid_t pc_spawn(struct pc_server *server, const char *cmd, const char *what)
{
	if (!cmd || !*cmd) {
		return -1;
	}
	pid_t pid = fork();
	if (pid < 0) {
		wlr_log_errno(WLR_ERROR, "fork");
		return -1;
	}
	if (pid == 0) {
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL); /* the event loop blocks some */
		signal(SIGPIPE, SIG_DFL);
		setsid();
		execl("/bin/sh", "/bin/sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	struct pc_child *c = calloc(1, sizeof(*c));
	c->pid = pid;
	c->what = strdup(what ? what : "");
	c->started = pc_monotonic_seconds();
	wl_list_insert(&server->children, &c->link);
	wlr_log(WLR_INFO, "started %s (pid %d): %s", *c->what ? c->what : "program", pid, cmd);
	return pid;
}

static void start_shell(struct pc_server *server)
{
	if (server->config.shell[0]) {
		pc_spawn(server, server->config.shell, "shell");
	} else {
		pc_spawn(server, server->config.terminal, "terminal");
	}
}

/* The shell ended. If it never really started (not installed, crashed at
 * once) open a terminal instead so the session is usable; if it ran a while,
 * restart it like Windows restarts Explorer, at most 5 times a minute. */
static void shell_exited(struct pc_server *server, struct pc_child *c, int status)
{
	long now = pc_monotonic_seconds();
	long ran = now - c->started;
	wlr_log(WLR_ERROR, "the shell exited (status %d) after %lds", status, ran);
	if (ran < 10) {
		wlr_log(WLR_ERROR, "the shell did not start; opening a terminal instead");
		pc_spawn(server, server->config.terminal, "terminal");
		return;
	}
	if (now - server->shell_restart_window > 60) {
		server->shell_restart_window = now;
		server->shell_restarts = 0;
	}
	if (++server->shell_restarts <= 5) {
		start_shell(server);
	} else {
		pc_spawn(server, server->config.terminal, "terminal");
	}
}

static int handle_sigchld(int sig, void *data)
{
	struct pc_server *server = data;
	struct pc_child *c, *tmp;
	wl_list_for_each_safe(c, tmp, &server->children, link) {
		int status;
		pid_t r = waitpid(c->pid, &status, WNOHANG);
		if (r != c->pid) {
			continue;
		}
		wl_list_remove(&c->link);
		pc_lock_child_exited(server, c->pid);
		if (!strcmp(c->what, "shell")) {
			shell_exited(server, c, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
		}
		free(c->what);
		free(c);
	}
	return 0;
}

static int handle_terminate(int sig, void *data)
{
	struct pc_server *server = data;
	wlr_log(WLR_INFO, "signal %d: shutting down", sig);
	wl_display_terminate(server->display);
	return 0;
}

static void kill_children(struct pc_server *server)
{
	struct pc_child *c, *tmp;
	wl_list_for_each(c, &server->children, link) {
		kill(-c->pid, SIGTERM);
	}
	/* give them a moment, then reap */
	for (int i = 0; i < 20 && !wl_list_empty(&server->children); i++) {
		wl_list_for_each_safe(c, tmp, &server->children, link) {
			if (waitpid(c->pid, NULL, WNOHANG) == c->pid) {
				wl_list_remove(&c->link);
				free(c->what);
				free(c);
			}
		}
		if (!wl_list_empty(&server->children)) {
			usleep(50 * 1000);
		}
	}
	wl_list_for_each_safe(c, tmp, &server->children, link) {
		kill(-c->pid, SIGKILL);
		waitpid(c->pid, NULL, 0);
		wl_list_remove(&c->link);
		free(c->what);
		free(c);
	}
}

static void user_config_path(char *path, size_t len);
static void load_config(struct pc_config *c, const char *extra);

/* SIGHUP ("portals-compositor config set", Settings): take the settings that
 * can change while running. Screens, keyboard and theme need a new session. */
static const char *reload_path;
static int handle_reload(int sig, void *data)
{
	struct pc_server *server = data;
	struct pc_config fresh;
	load_config(&fresh, reload_path);
	struct pc_config *c = &server->config;
	c->night_light = fresh.night_light;
	c->night_temp = fresh.night_temp;
	c->night_from = fresh.night_from;
	c->night_to = fresh.night_to;
	c->screen_off_secs = fresh.screen_off_secs;
	c->lock_secs = fresh.lock_secs;
	c->locked_screen_off_secs = fresh.locked_screen_off_secs;
	c->lock_before_sleep = fresh.lock_before_sleep;
	c->lock_restart = fresh.lock_restart;
	c->lock_logind_unlock = fresh.lock_logind_unlock;
	snprintf(c->lock_command, sizeof(c->lock_command), "%s", fresh.lock_command);
	c->output_persist = fresh.output_persist;
	pc_config_finish(&fresh);
	wlr_log(WLR_INFO, "settings re-read");
	server->night_temp = -1;   /* apply again */
	pc_night_light_update(server);
	if (c->night_light == 2 && !server->night_timer) {
		server->night_timer = wl_event_loop_add_timer(server->loop, pc_night_tick, server);
		wl_event_source_timer_update(server->night_timer, 60 * 1000);
	}
	pc_idle_reset(server);
	if (c->lock_before_sleep) {
		pc_logind_take_sleep_inhibitor(server);
	} else {
		pc_logind_release_sleep(server);
	}
	return 0;
}

static int config_command(int argc, char **argv)
{
	if (argc != 3 || strcmp(argv[0], "set")) {
		fprintf(stderr, "usage: portals-compositor config set KEY VALUE\n");
		return 2;
	}
	struct pc_config scratch;
	pc_config_defaults(&scratch);
	if (!pc_config_set(&scratch, argv[1], argv[2])) {
		fprintf(stderr, "portals-compositor: bad setting %s = %s\n", argv[1], argv[2]);
		pc_config_finish(&scratch);
		return 2;
	}
	pc_config_finish(&scratch);
	char path[1024];
	user_config_path(path, sizeof(path));
	if (!path[0] || !pc_config_set_key(path, argv[1], argv[2])) {
		fprintf(stderr, "portals-compositor: cannot write %s\n", path);
		return 1;
	}
	/* the running compositor (our parent's) re-reads it */
	const char *pid = getenv("PORTALS_COMPOSITOR_PID");
	if (pid && atoi(pid) > 1) {
		kill(atoi(pid), SIGHUP);
	}
	return 0;
}

static void usage(void)
{
	printf("usage: portals-compositor [--config FILE] [--control SOCKET] [--no-autostart]\n"
		"       portals-compositor msg COMMAND...   (needs PORTALS_COMPOSITOR_CONTROL)\n"
		"       portals-compositor config set KEY VALUE\n"
		"       portals-compositor --version\n"
		"Settings: /etc/portals/compositor.conf, ~/.config/portals/compositor.conf\n");
}

static void user_config_path(char *path, size_t len)
{
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	path[0] = '\0';
	if (xdg && *xdg) {
		snprintf(path, len, "%s/portals/compositor.conf", xdg);
	} else if (home && *home) {
		snprintf(path, len, "%s/.config/portals/compositor.conf", home);
	}
}

static void load_config(struct pc_config *c, const char *extra)
{
	pc_config_defaults(c);
	pc_config_load_keyboard_defaults(c, "/etc/default/keyboard");
	pc_config_load(c, "/etc/portals/compositor.conf");
	char path[1024];
	user_config_path(path, sizeof(path));
	if (path[0]) {
		pc_config_load(c, path);
	}
	/* display changes (Settings, wlr-randr) are saved here */
	char user[sizeof(c->user_config)];
	snprintf(user, sizeof(user), "%s", path);
	if (extra && !pc_config_load(c, extra)) {
		fprintf(stderr, "portals-compositor: cannot read %s\n", extra);
	}
	snprintf(c->user_config, sizeof(c->user_config), "%s", user);
}

int main(int argc, char *argv[])
{
	if (argc >= 2 && !strcmp(argv[1], "msg")) {
		return pc_control_client(getenv("PORTALS_COMPOSITOR_CONTROL"), argc - 2, argv + 2);
	}
	if (argc >= 2 && !strcmp(argv[1], "config")) {
		return config_command(argc - 2, argv + 2);
	}
	const char *config_file = NULL;
	const char *control = getenv("PORTALS_COMPOSITOR_CONTROL");
	bool autostart = true;
	static const struct option opts[] = {
		{ "config", required_argument, NULL, 'c' },
		{ "control", required_argument, NULL, 'C' },
		{ "no-autostart", no_argument, NULL, 'n' },
		{ "version", no_argument, NULL, 'v' },
		{ "help", no_argument, NULL, 'h' },
		{ 0 },
	};
	int opt;
	while ((opt = getopt_long(argc, argv, "c:C:nvh", opts, NULL)) != -1) {
		switch (opt) {
		case 'c': config_file = optarg; break;
		case 'C': control = optarg; break;
		case 'n': autostart = false; break;
		case 'v': printf("portals-compositor %s\n", PC_VERSION); return 0;
		case 'h': usage(); return 0;
		default: usage(); return 2;
		}
	}

	wlr_log_init(getenv("PORTALS_COMPOSITOR_DEBUG") ? WLR_DEBUG : WLR_INFO, NULL);
	signal(SIGPIPE, SIG_IGN);

	struct pc_server server = { 0 };
	server.control_fd = -1;
	wl_list_init(&server.children);
	load_config(&server.config, config_file);
	if (server.config.cursor_theme[0]) {
		setenv("XCURSOR_THEME", server.config.cursor_theme, true);
	}
	char size[16];
	snprintf(size, sizeof(size), "%d", server.config.cursor_size);
	setenv("XCURSOR_SIZE", size, true);

	server.display = wl_display_create();
	server.loop = wl_display_get_event_loop(server.display);
	/* DRM + libinput on a real screen (through libseat), headless with
	 * WLR_BACKENDS=headless, nested in a window under another compositor. */
	server.backend = wlr_backend_autocreate(server.loop, &server.session);
	if (!server.backend) {
		wlr_log(WLR_ERROR, "no backend: cannot open the screen (no seat access?)");
		return 1;
	}
	server.renderer = wlr_renderer_autocreate(server.backend);
	if (!server.renderer) {
		wlr_log(WLR_ERROR, "no renderer");
		return 1;
	}
	wlr_renderer_init_wl_display(server.renderer, server.display);
	server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
	if (!server.allocator) {
		wlr_log(WLR_ERROR, "no allocator");
		return 1;
	}

	server.compositor = wlr_compositor_create(server.display, 6, server.renderer);
	wlr_subcompositor_create(server.display);
	wlr_data_device_manager_create(server.display);
	wlr_primary_selection_v1_device_manager_create(server.display);
	wlr_data_control_manager_v1_create(server.display);   /* clipboard managers */
	wlr_viewporter_create(server.display);
	wlr_single_pixel_buffer_manager_v1_create(server.display);
	wlr_fractional_scale_manager_v1_create(server.display, 1);
	wlr_presentation_create(server.display, server.backend);
	wlr_screencopy_manager_v1_create(server.display);     /* screenshots, screen sharing (portal-wlr) */
	wlr_export_dmabuf_manager_v1_create(server.display);
	server.ftl_mgr = wlr_foreign_toplevel_manager_v1_create(server.display);
	/* "export a window" for portals: file pickers stay over the right window */
	struct wlr_xdg_foreign_registry *foreign = wlr_xdg_foreign_registry_create(server.display);
	wlr_xdg_foreign_v1_create(server.display, foreign);
	wlr_xdg_foreign_v2_create(server.display, foreign);
	pc_idle_init(&server);

	/* The scene graph, bottom to top. */
	server.scene = wlr_scene_create();
	struct pc_color bg = server.config.theme.background;
	float bgc[4] = { bg.r, bg.g, bg.b, 1 };
	server.background = wlr_scene_rect_create(&server.scene->tree, 0, 0, bgc);
	server.layer_tree[0] = wlr_scene_tree_create(&server.scene->tree);
	server.layer_tree[1] = wlr_scene_tree_create(&server.scene->tree);
	server.view_tree = wlr_scene_tree_create(&server.scene->tree);
	server.layer_tree[2] = wlr_scene_tree_create(&server.scene->tree);
	server.fullscreen_tree = wlr_scene_tree_create(&server.scene->tree);
	server.layer_tree[3] = wlr_scene_tree_create(&server.scene->tree);
	server.unmanaged_tree = wlr_scene_tree_create(&server.scene->tree);
	server.ui_tree = wlr_scene_tree_create(&server.scene->tree);
	server.drag_tree = wlr_scene_tree_create(&server.scene->tree);
	pc_lock_init(&server);  /* the lock screen goes above everything */

	pc_output_init(&server);
	server.scene_layout = wlr_scene_attach_output_layout(server.scene, server.output_layout);
	wlr_xdg_output_manager_v1_create(server.display, server.output_layout);
	pc_xdg_init(&server);
	pc_layer_init(&server);
	pc_input_init(&server);
	pc_pointer_init(&server);
	pc_text_input_init(&server);
	pc_display_init(&server);

	server.sigchld = wl_event_loop_add_signal(server.loop, SIGCHLD, handle_sigchld, &server);
	server.sigterm = wl_event_loop_add_signal(server.loop, SIGTERM, handle_terminate, &server);
	server.sigint = wl_event_loop_add_signal(server.loop, SIGINT, handle_terminate, &server);
	reload_path = config_file;
	struct wl_event_source *sighup =
		wl_event_loop_add_signal(server.loop, SIGHUP, handle_reload, &server);
	char pidbuf[16];
	snprintf(pidbuf, sizeof(pidbuf), "%d", (int)getpid());
	setenv("PORTALS_COMPOSITOR_PID", pidbuf, true);   /* for "config set" */

	server.socket = wl_display_add_socket_auto(server.display);
	if (!server.socket) {
		wlr_log(WLR_ERROR, "cannot create the Wayland socket");
		wlr_backend_destroy(server.backend);
		return 1;
	}
	if (!wlr_backend_start(server.backend)) {
		wlr_log(WLR_ERROR, "cannot start the backend");
		wlr_backend_destroy(server.backend);
		wl_display_destroy(server.display);
		return 1;
	}
	setenv("WAYLAND_DISPLAY", server.socket, true);
#if HAVE_XWAYLAND
	if (server.config.xwayland) {
		pc_xwayland_init(&server);
	} else {
		unsetenv("DISPLAY");
	}
#else
	unsetenv("DISPLAY");
#endif
	if (control && *control) {
		pc_control_init(&server, control);
	}
	pc_logind_init(&server);
	wlr_log(WLR_INFO, "portals-compositor %s on WAYLAND_DISPLAY=%s", PC_VERSION,
		server.socket);

	if (autostart) {
		for (int i = 0; i < server.config.n_autostart; i++) {
			pc_spawn(&server, server.config.autostart[i], "");
		}
		start_shell(&server);
	}

	wl_display_run(server.display);

	/* shutdown */
	wlr_log(WLR_INFO, "portals-compositor: bye");
	server.shutting_down = true;
	pc_control_finish(&server);
	pc_logind_finish(&server);
	kill_children(&server);
	wl_display_destroy_clients(server.display);
#if HAVE_XWAYLAND
	pc_xwayland_finish(&server);
#endif
	wl_event_source_remove(server.sigchld);
	wl_event_source_remove(server.sigterm);
	wl_event_source_remove(server.sigint);
	wl_event_source_remove(sighup);
	/* wlroots 0.18 wants listeners off its globals before they go */
	wl_list_remove(&server.new_lock.link);
	wl_list_remove(&server.new_idle_inhibitor.link);
	wl_list_remove(&server.output_power_set_mode.link);
	wl_list_remove(&server.output_mgr_apply.link);
	wl_list_remove(&server.output_mgr_test.link);
	wl_list_remove(&server.gamma_set.link);
	wl_list_remove(&server.new_constraint.link);
	wl_list_remove(&server.new_kbd_inhibitor.link);
	if (server.virtual_pointer) {
		wl_list_remove(&server.new_virtual_pointer.link);
		wl_list_remove(&server.new_virtual_keyboard.link);
	}
	pc_text_input_finish(&server);
	if (server.idle_timer) {
		wl_event_source_remove(server.idle_timer);
	}
	if (server.night_timer) {
		wl_event_source_remove(server.night_timer);
	}
	wlr_scene_node_destroy(&server.scene->tree.node);
	pc_input_finish(&server);
	wlr_allocator_destroy(server.allocator);
	wlr_renderer_destroy(server.renderer);
	wlr_backend_destroy(server.backend);
	wl_display_destroy(server.display);
	pc_config_finish(&server.config);
	return 0;
}
