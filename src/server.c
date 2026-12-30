// SPDX-License-Identifier: GPL-2.0-only
#define _POSIX_C_SOURCE 200809L
#include "config.h"
#if HAVE_SCENEFX
#include <scenefx/render/fx_renderer/fx_renderer.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
struct wlr_allocator *wlr_gbm_allocator_create(int fd);

/*
 * TEST ONLY (WEX_BLUR_TEST_VGEM=1, headless CI on Mesa llvmpipe with the vgem kernel module): llvmpipe must mmap the
 * dumb DMA-BUFs wlroots exports, which needs DRM_RDWR on the PRIME fd. This interposes libdrm's function for the whole
 * process, so it only changes the flags when the variable is set; real GPU sessions never set it.
 */
static bool wex_test_vgem(void)
{
	const char *value = getenv("WEX_BLUR_TEST_VGEM");
	return value && !strcmp(value, "1");
}

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd);
int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
	static int (*orig)(int, uint32_t, uint32_t, int *) = NULL;
	if (!orig) {
		orig = dlsym(RTLD_NEXT, "drmPrimeHandleToFD");
	}
	if (wex_test_vgem()) {
		flags |= 2; /* DRM_RDWR */
	}
	return orig(fd, handle, flags, prime_fd);
}
#endif
#include <drm.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <wlr/render/dmabuf.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include "protocols/xx-zones.h"
#include "protocols/wex-exclusive.h"
#include "protocols/wex-window.h"
#include "protocols/pointer-warp.h"
#include "protocols/toplevel-icon.h"
#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/multi.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_drm.h>
#include <wlr/types/wlr_export_dmabuf_v1.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_security_context_v1.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_content_type_v1.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_tablet_v2.h>
#include <wlr/types/wlr_xdg_foreign_registry.h>
#include <wlr/types/wlr_xdg_foreign_v1.h>
#include <wlr/types/wlr_xdg_foreign_v2.h>

#if HAVE_XWAYLAND
#include <wlr/xwayland.h>
#include "xwayland-shell-v1-protocol.h"
#endif

#include "drm-lease-v1-protocol.h"
#include "common/macros.h"
#include "common/scaled-scene-buffer.h"
#include "config/rcxml.h"
#include "debug.h"
#include "config/session.h"
#include "decorations.h"
#include "desktop-entry.h"
#include "idle.h"
#include "input/keyboard.h"
#include "labwc.h"
#include "layers.h"
#include "magnifier.h"
#include "menu/menu.h"
#include "output-state.h"
#include "output-virtual.h"
#include "regions.h"
#include "resize-indicator.h"
#include "theme.h"
#include "view.h"
#include "workspaces.h"
#include "xwayland.h"

#define LAB_WLR_COMPOSITOR_VERSION 5
#define LAB_WLR_FRACTIONAL_SCALE_V1_VERSION 1
#define LAB_WLR_LINUX_DMABUF_VERSION 4
#define EXT_FOREIGN_TOPLEVEL_LIST_VERSION 1

static struct wlr_compositor *compositor;
static struct wl_event_source *sighup_source;
static struct wl_event_source *sigint_source;
static struct wl_event_source *sigterm_source;
static struct wl_event_source *sigchld_source;
static struct wl_event_source *sigusr1_source;
static struct wl_event_source *sigusr2_source;

static void
reload_config_and_theme(struct server *server)
{
	scaled_scene_buffer_invalidate_sharing();
	rcxml_finish();
	rcxml_read(rc.config_file);
	theme_finish(server->theme);
	theme_init(server->theme, server, rc.theme_name);

#if HAVE_LIBSFDO
	desktop_entry_finish(server);
	desktop_entry_init(server);
#endif

	struct view *view;
	wl_list_for_each(view, &server->views, link) {
		view_reload_ssd(view);
	}

	menu_reconfigure(server);
	seat_reconfigure(server);
	regions_reconfigure(server);
	resize_indicator_reconfigure(server);
	kde_server_decoration_update_default();
	workspaces_reconfigure(server);
}

static int
handle_sighup(int signal, void *data)
{
	struct server *server = data;

	keyboard_cancel_all_keybind_repeats(&server->seat);
	session_environment_init();
	reload_config_and_theme(server);
	output_virtual_update_fallback(server);
	return 0;
}

static int
handle_sigterm(int signal, void *data)
{
	struct wl_display *display = data;

	wl_display_terminate(display);
	return 0;
}

static int
handle_sigusr1(int signal, void *data)
{
	debug_dump_scene_full(data);
	return 0;
}

/*
 * FOR TESTS ONLY. With WEX_LAB_OUTPUT_HOTPLUG set, SIGUSR2 unplugs an output (the one a shell window is not topmost on, else the
 * last) and, called again, plugs a new headless one: the hot-unplug paths cannot be driven from a headless lab otherwise (wex
 * set_topmost state is kept per output; BINT-31). Without the variable the signal does nothing.
 */
static int
handle_sigusr2(int signal, void *data)
{
	static bool unplugged;
	struct server *server = data;
	if (!getenv("WEX_LAB_OUTPUT_HOTPLUG")) {
		return 0;
	}
	if (!unplugged) {
		struct output *victim = wex_lab_notopmost_output(server);
		const char *which = getenv("WEX_LAB_OUTPUT_HOTPLUG");
		if (!victim && !wl_list_empty(&server->outputs)) {
			/* "first": the first output (the others move up in the layout); anything else: the last */
			victim = which && !strcmp(which, "first")
				? wl_container_of(server->outputs.next, victim, link)
				: wl_container_of(server->outputs.prev, victim, link);
		}
		if (victim) {
			fprintf(stderr, "HOTPLUG unplug %s\n", victim->wlr_output->name);
			wlr_output_destroy(victim->wlr_output);
			unplugged = true;
		}
	} else {
		fprintf(stderr, "HOTPLUG plug\n");
		output_virtual_add(server, "HEADLESS-PLUG", NULL);
		unplugged = false;
	}
	return 0;
}

static int
handle_sigchld(int signal, void *data)
{
	siginfo_t info;
	info.si_pid = 0;
	struct server *server = data;

	/* First call waitid() with NOWAIT which doesn't consume the zombie */
	if (waitid(P_ALL, /*id*/ 0, &info, WEXITED | WNOHANG | WNOWAIT) == -1) {
		return 0;
	}

	if (info.si_pid == 0) {
		/* No children in waitable state */
		return 0;
	}

#if HAVE_XWAYLAND
	/* Ensure that we do not break xwayland lazy initialization */
	if (server->xwayland && server->xwayland->server
			&& info.si_pid == server->xwayland->server->pid) {
		return 0;
	}
#endif

	/* And then do the actual (consuming) lookup again */
	int ret = waitid(P_PID, info.si_pid, &info, WEXITED);
	if (ret == -1) {
		wlr_log(WLR_ERROR, "blocking waitid() for %ld failed: %d",
			(long)info.si_pid, ret);
		return 0;
	}

	switch (info.si_code) {
	case CLD_EXITED:
		wlr_log(info.si_status == 0 ? WLR_DEBUG : WLR_ERROR,
			"spawned child %ld exited with %d",
			(long)info.si_pid, info.si_status);
		break;
	case CLD_KILLED:
	case CLD_DUMPED:
		; /* works around "a label can only be part of a statement" */
		const char *signame = strsignal(info.si_status);
		wlr_log(WLR_ERROR,
			"spawned child %ld terminated with signal %d (%s)",
				(long)info.si_pid, info.si_status,
				signame ? signame : "unknown");
		break;
	default:
		wlr_log(WLR_ERROR,
			"spawned child %ld terminated unexpectedly: %d"
			" please report", (long)info.si_pid, info.si_code);
	}

	if (info.si_pid == server->primary_client_pid) {
		wlr_log(WLR_INFO, "primary client %ld exited", (long)info.si_pid);
		wl_display_terminate(server->wl_display);
	}

	return 0;
}

static void
handle_drm_lease_request(struct wl_listener *listener, void *data)
{
	struct wlr_drm_lease_request_v1 *req = data;
	struct wlr_drm_lease_v1 *lease = wlr_drm_lease_request_v1_grant(req);
	if (!lease) {
		wlr_log(WLR_ERROR, "Failed to grant lease request");
		wlr_drm_lease_request_v1_reject(req);
		return;
	}

	for (size_t i = 0; i < req->n_connectors; ++i) {
		struct output *output = req->connectors[i]->output->data;
		if (!output) {
			continue;
		}

		wlr_output_state_set_enabled(&output->pending, false);
		output_state_commit(output);

		wlr_output_layout_remove(output->server->output_layout,
			output->wlr_output);
		output->scene_output = NULL;

		output->leased = true;
	}
}

static bool
protocol_is_privileged(const struct wl_interface *iface)
{
	static const char * const rejected[] = {
		"wp_drm_lease_device_v1",
		"zwlr_gamma_control_manager_v1",
		"zwlr_output_manager_v1",
		"zwlr_output_power_manager_v1",
		"zwp_input_method_manager_v2",
		"zwlr_virtual_pointer_manager_v1",
		"zwp_virtual_keyboard_manager_v1",
		"zwlr_export_dmabuf_manager_v1",
		"zwlr_screencopy_manager_v1",
		"zwlr_data_control_manager_v1",
		"wp_security_context_manager_v1",
		"ext_idle_notifier_v1",
		"zcosmic_workspace_manager_v1",
		"zwlr_foreign_toplevel_manager_v1",
		"ext_foreign_toplevel_list_v1",
		"ext_session_lock_manager_v1",
		"zwlr_layer_shell_v1",
	};
	for (size_t i = 0; i < ARRAY_SIZE(rejected); i++) {
		if (!strcmp(iface->name, rejected[i])) {
			return true;
		}
	}
	return false;
}

/*
 * WineExplorer: nobody may lock the session with a surface of its own or put a layer over everything (BINT-54). Nothing in
 * WineExplorer uses these two: the lock screen is LightDM's, the taskbar and the desktop are wex_window_v1 layers. The
 * private socket is no protection, every Windows program connects there. tests/wex sees them with WEXCOMP_TEST_PROTOCOLS=1.
 */
static bool
protocol_is_closed(const struct wl_interface *iface)
{
	return !strcmp(iface->name, "ext_session_lock_manager_v1") || !strcmp(iface->name, "zwlr_layer_shell_v1");
}

/*
 * WineExplorer: the protocols that make a client part of the shell. Panels and desktop layers, the lock screen,
 * display configuration and control of other clients' windows belong to Explorer, so only clients of the private
 * wex-shell socket (Explorer and the Windows programs it starts) see them. Native programs on the ordinary socket
 * and sandboxed ones do not. Protocols that read (screen capture, the window list, idle state, the clipboard) or
 * help input (input methods, virtual keyboards and pointers) stay open: XP lets any program read the screen and
 * the windows, and input methods and clipboard managers are native programs.
 */
static bool
protocol_is_shell_only(const struct wl_interface *iface)
{
	static const char * const shell_only[] = {
		"zwlr_layer_shell_v1",
		"ext_session_lock_manager_v1",
		"zwlr_output_manager_v1",
		"zwlr_output_power_manager_v1",
		"zwlr_gamma_control_manager_v1",
		"zwlr_foreign_toplevel_manager_v1",
		"zcosmic_workspace_manager_v1",
		"ext_workspace_manager_v1",
	};
	for (size_t i = 0; i < ARRAY_SIZE(shell_only); i++) {
		if (!strcmp(iface->name, shell_only[i])) {
			return true;
		}
	}
	return false;
}

static bool
allow_for_sandbox(const struct wlr_security_context_v1_state *security_state,
		const struct wl_interface *iface)
{
	if (!strcmp(iface->name, "security_context_manager_v1")) {
		return false;
	}

	/* protocols are split into 3 blocks, from least privileges to highest privileges */
	static const char * const allowed_protocols[] = {
		/* absolute base */
		"wl_shm",
		"wl_compositor",
		"wl_subcompositor",
		"wl_data_device_manager", /* would be great if we could drop this one */
		"wl_seat",
		"xdg_wm_base",
		/* enhanced */
		"wl_output",
		"wl_drm",
		"zwp_linux_dmabuf_v1",
		"zwp_primary_selection_device_manager_v1",
		"zwp_text_input_manager_v3",
		"zwp_pointer_gestures_v1",
		"wp_cursor_shape_manager_v1",
		"zwp_relative_pointer_manager_v1",
		"xdg_activation_v1",
		"org_kde_kwin_server_decoration_manager",
		"zxdg_decoration_manager_v1",
		"wp_presentation",
		"wp_viewporter",
		"wp_single_pixel_buffer_manager_v1",
		"wp_fractional_scale_manager_v1",
		"wp_tearing_control_manager_v1",
		"xdg_toplevel_icon_manager_v1",
		"zwp_tablet_manager_v2",
		"zxdg_importer_v1",
		"zxdg_importer_v2",
		/* plus */
		"zxdg_exporter_v1",
		"zxdg_exporter_v2",
		"zwp_idle_inhibit_manager_v1",
		"zwp_pointer_constraints_v1",
		"zxdg_output_manager_v1",
	};

	for (size_t i = 0; i < ARRAY_SIZE(allowed_protocols); i++) {
		if (!strcmp(iface->name, allowed_protocols[i])) {
			return true;
		}
	}
	return false;
}

static bool
server_global_filter(const struct wl_client *client, const struct wl_global *global, void *data)
{
	const struct wl_interface *iface = wl_global_get_interface(global);
	struct server *server = (struct server *)data;
	/* Silence unused var compiler warnings */
	(void)iface; (void)server;

#if HAVE_XWAYLAND
	struct wl_client *xwayland_client = (server->xwayland && server->xwayland->server)
		? server->xwayland->server->client
		: NULL;

	if (client == xwayland_client) {
		/*
		 * Filter out wp_drm_lease_device_v1 for now as it is resulting in
		 * issues with Xwayland applications lagging over time.
		 *
		 * https://github.com/labwc/labwc/issues/553
		 */
		if (!strcmp(iface->name, wp_drm_lease_device_v1_interface.name)) {
			return false;
		}
	} else if (!strcmp(iface->name, xwayland_shell_v1_interface.name)) {
		/* Filter out the xwayland shell for usual clients */
		return false;
	}
#endif

	if (server->wex_window_manager && global == server->wex_window_manager->global) {
		return wex_client_is_privileged(client, server);
	}
	if (protocol_is_closed(iface) && !server->wex_test_protocols) {
		return false;
	}
	if (protocol_is_shell_only(iface) && !wex_client_is_privileged(client, server)) {
		return false;
	}

	/* Do not allow security_context_manager_v1 to clients with a security context attached */
	const struct wlr_security_context_v1_state *security_context =
		wlr_security_context_manager_v1_lookup_client(
			server->security_context_manager_v1, (struct wl_client *)client);
	if (security_context && global == server->security_context_manager_v1->global) {
		return false;
	} else if (security_context) {
		/*
		 * We are using an allow list for sandboxes to not
		 * accidentally leak a new privileged protocol.
		 */
		bool allow = allow_for_sandbox(security_context, iface);
		/*
		 * TODO: The following call is basically useless right now
		 *       and should be replaced with
		 *       assert(allow || protocol_is_privileged(iface));
		 *       This ensures that our lists are in sync with what
		 *       protocols labwc supports.
		 */
		if (!allow && !protocol_is_privileged(iface)) {
			wlr_log(WLR_ERROR, "Blocking unknown protocol %s", iface->name);
		} else if (!allow) {
			wlr_log(WLR_DEBUG, "Blocking %s for security context %s->%s->%s",
				iface->name, security_context->sandbox_engine,
				security_context->app_id, security_context->instance_id);
		}
		return allow;
	}

	return true;
}

/*
 * This message is intended to help users who are trying labwc on
 * clean/minimalist systems without existing Desktop Environments (possibly
 * through Virtual Managers) where polkit is missing or GPU drivers do not
 * exist, in the hope that it will reduce the time required to get labwc running
 * and prevent some troubleshooting steps.
 */
static const char helpful_seat_error_message[] =
"\n"
"Some friendly trouble-shooting help\n"
"===================================\n"
"\n"
"If a seat could not be created, this may be caused by lack of permission to the\n"
"seat, input and video groups. If you are using a systemd setup, try installing\n"
"polkit (sometimes called policykit-1). For other setups, search your OS/Distro's\n"
"documentation on how to use seatd, elogind or similar. This is likely to involve\n"
"manually adding users to groups.\n"
"\n"
"If the above does not work, try running with `WLR_RENDERER=pixman labwc` in\n"
"order to use the software rendering fallback\n";

static void
get_headless_backend(struct wlr_backend *backend, void *data)
{
	if (wlr_backend_is_headless(backend)) {
		struct wlr_backend **headless = data;
		*headless = backend;
	}
}

static void
find_real_backend(struct wlr_backend *backend, void *data)
{
	if (!wlr_backend_is_headless(backend)) {
		*(bool *)data = true;
	}
}

static void
handle_renderer_lost(struct wl_listener *listener, void *data)
{
	struct server *server = wl_container_of(listener, server, renderer_lost);

	wlr_log(WLR_INFO, "Re-creating renderer after GPU reset");

#if HAVE_SCENEFX
	/*
	 * A SceneFX build has no other renderer: SceneFX's scene asserts in
	 * fx_get_renderer (B148) on one that is not the fx renderer, so a failed
	 * re-creation ends the compositor, as server_init does.
	 */
	struct wlr_renderer *renderer = fx_renderer_create(server->backend);
	if (!renderer) {
		wlr_log(WLR_ERROR, "Unable to re-create the SceneFX renderer after GPU reset (a SceneFX build cannot use another renderer)");
		exit(EXIT_FAILURE);
	}
	wlr_log(WLR_INFO, "Re-created SceneFX renderer after GPU reset");
#else
	struct wlr_renderer *renderer = wlr_renderer_autocreate(server->backend);
#endif
	if (!renderer) {
		wlr_log(WLR_ERROR, "Unable to create renderer");
		return;
	}

	struct wlr_allocator *allocator =
		wlr_allocator_autocreate(server->backend, renderer);
	if (!allocator) {
		wlr_log(WLR_ERROR, "Unable to create allocator");
		wlr_renderer_destroy(renderer);
		return;
	}

	struct wlr_renderer *old_renderer = server->renderer;
	struct wlr_allocator *old_allocator = server->allocator;
	server->renderer = renderer;
	server->allocator = allocator;

	wl_list_remove(&server->renderer_lost.link);
	wl_signal_add(&server->renderer->events.lost, &server->renderer_lost);

	wlr_compositor_set_renderer(compositor, renderer);

	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		wlr_output_init_render(output->wlr_output,
			server->allocator, server->renderer);
	}

	reload_config_and_theme(server);

	magnify_reset();

	wlr_allocator_destroy(old_allocator);
	wlr_renderer_destroy(old_renderer);
}

static int
drm_ioctl_retry(int fd, unsigned long request, void *arg)
{
	int ret;
	do {
		ret = ioctl(fd, request, arg);
	} while (ret == -1 && (errno == EINTR || errno == EAGAIN));
	return ret;
}

static bool
check_dmabuf_with_renderer(struct server *server, struct wlr_dmabuf_attributes *attribs)
{
	struct wlr_texture *texture = wlr_texture_from_dmabuf(server->renderer, attribs);
	if (!texture) {
		return false;
	}
	wlr_texture_destroy(texture);
	return true;
}

/*
 * BGFX-4: wlroots 0.18 checks a client DMA-BUF by a PRIME import on the main
 * device and a GEM_CLOSE of the handle, and refuses the buffer when the close
 * fails. vmwgfx (VirtualBox VMSVGA, VMware) fails that close with EINVAL, so
 * every client DMA-BUF was refused (create_immed then killed the client). This
 * is the same check, but once a close fails, buffers are checked by importing
 * them into the renderer, which is what drawing them needs; the renderer's
 * driver releases what it imports. The one handle whose close failed stays
 * open until the compositor exits.
 */
static bool
handle_check_dmabuf(struct wlr_dmabuf_attributes *attribs, void *data)
{
	struct server *server = data;
	static bool close_fails;

	if (close_fails) {
		return check_dmabuf_with_renderer(server, attribs);
	}
	int drm_fd = server->linux_dmabuf->main_device_fd;
	if (drm_fd < 0) {
		return true;
	}
	for (int i = 0; i < attribs->n_planes; i++) {
		struct drm_prime_handle prime = { .fd = attribs->fd[i] };
		if (drm_ioctl_retry(drm_fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) != 0) {
			wlr_log_errno(WLR_DEBUG, "Failed to import DMA-BUF FD");
			return false;
		}
		struct drm_gem_close gem_close = { .handle = prime.handle };
		if (drm_ioctl_retry(drm_fd, DRM_IOCTL_GEM_CLOSE, &gem_close) != 0) {
			wlr_log_errno(WLR_INFO, "Closing an imported DMA-BUF handle failed"
				" (vmwgfx); checking client DMA-BUFs by a renderer import from now on");
			close_fails = true;
			return check_dmabuf_with_renderer(server, attribs);
		}
	}
	return true;
}

void
server_init(struct server *server)
{
	server->primary_client_pid = -1;
	server->wl_display = wl_display_create();
	if (!server->wl_display) {
		wlr_log(WLR_ERROR, "cannot allocate a wayland display");
		exit(EXIT_FAILURE);
	}

	wl_display_set_global_filter(server->wl_display, server_global_filter, server);

	/* Catch SIGHUP */
	struct wl_event_loop *event_loop = NULL;
	event_loop = wl_display_get_event_loop(server->wl_display);
	sighup_source = wl_event_loop_add_signal(
		event_loop, SIGHUP, handle_sighup, server);
	sigint_source = wl_event_loop_add_signal(
		event_loop, SIGINT, handle_sigterm, server->wl_display);
	sigterm_source = wl_event_loop_add_signal(
		event_loop, SIGTERM, handle_sigterm, server->wl_display);
	sigchld_source = wl_event_loop_add_signal(
		event_loop, SIGCHLD, handle_sigchld, server);
	sigusr1_source = wl_event_loop_add_signal(
		event_loop, SIGUSR1, handle_sigusr1, server);
	sigusr2_source = wl_event_loop_add_signal(
		event_loop, SIGUSR2, handle_sigusr2, server);
	server->wl_event_loop = event_loop;

	/*
	 * Prevent wayland clients that request the X11 clipboard but closing
	 * their read fd prematurely to crash labwc because of the unhandled
	 * SIGPIPE signal. It is caused by wlroots trying to write the X11
	 * clipboard data to the closed fd of the wayland client.
	 * See https://github.com/labwc/labwc/issues/890#issuecomment-1524962995
	 * for a reproducer involving xclip and wl-paste | head -c 1.
	 */
	signal(SIGPIPE, SIG_IGN);

	/*
	 * The backend is a feature which abstracts the underlying input and
	 * output hardware. The autocreate option will choose the most suitable
	 * backend based on the current environment, such as opening an x11
	 * window if an x11 server is running.
	 */
	server->backend = wlr_backend_autocreate(
		server->wl_event_loop, &server->session);
	if (!server->backend) {
		wlr_log(WLR_ERROR, "unable to create backend");
		fprintf(stderr, helpful_seat_error_message);
		exit(EXIT_FAILURE);
	}

	/*
	 * Only when every backend is headless: a user's programs can write to the files the session takes its environment
	 * from, and the variable alone would open these protocols at the next logon.
	 */
	const char *test_protocols = getenv("WEXCOMP_TEST_PROTOCOLS");
	if (test_protocols && !strcmp(test_protocols, "1")) {
		bool real = !wlr_backend_is_multi(server->backend) && !wlr_backend_is_headless(server->backend);
		if (wlr_backend_is_multi(server->backend)) {
			wlr_multi_for_each_backend(server->backend, find_real_backend, &real);
		}
		server->wex_test_protocols = !real;
		wlr_log(WLR_ERROR, "WEXCOMP_TEST_PROTOCOLS %s", real ? "ignored: the backend is not headless"
			: "set: session lock and layer shell are open on the private socket");
	}

	/* Create headless backend to enable adding virtual outputs later on */
	wlr_multi_for_each_backend(server->backend,
		get_headless_backend, &server->headless.backend);

	if (!server->headless.backend) {
		wlr_log(WLR_DEBUG, "manually creating headless backend");
		server->headless.backend = wlr_headless_backend_create(
			server->wl_event_loop);
	} else {
		wlr_log(WLR_DEBUG, "headless backend already exists");
	}

	if (!server->headless.backend) {
		wlr_log(WLR_ERROR, "unable to create headless backend");
		exit(EXIT_FAILURE);
	}
	wlr_multi_backend_add(server->backend, server->headless.backend);

	/*
	 * If we don't populate headless backend with a virtual output (that we
	 * create and immediately destroy), then virtual outputs being added
	 * later do not work properly when overlaid on real output. Content is
	 * drawn on the virtual output, but not drawn on the real output.
	 */
	wlr_output_destroy(wlr_headless_add_output(server->headless.backend, 0, 0));

	/*
	 * Autocreates a renderer, either Pixman, GLES2 or Vulkan for us. The
	 * user can also specify a renderer using the WLR_RENDERER env var.
	 * The renderer is responsible for defining the various pixel formats it
	 * supports for shared memory, this configures that for clients.
	 */
#if HAVE_SCENEFX
	/*
	 * A SceneFX build runs SceneFX's scene, which asserts (fx_get_renderer, B148) on any other renderer: the SceneFX
	 * renderer is the only one it can use, with a hardware GLES2 device or, without a render node, Mesa's surfaceless
	 * EGL (software). The pixman / plain-GLES fallback is the plain build, which is built without -Dscenefx (the
	 * session script starts wexcomp-fx only when a render node is accessible). WEX_BLUR is no longer read.
	 */
	server->renderer = fx_renderer_create(server->backend);
	if (!server->renderer) {
		wlr_log(WLR_ERROR, "unable to create the SceneFX renderer (a SceneFX build cannot use another renderer)");
		exit(EXIT_FAILURE);
	}
	server->fx_renderer = true;
	wlr_log(WLR_INFO, "Using SceneFX renderer");
#else
	server->renderer = wlr_renderer_autocreate(server->backend);
#endif
	if (!server->renderer) {
		wlr_log(WLR_ERROR, "unable to create renderer");
		exit(EXIT_FAILURE);
	}

	server->renderer_lost.notify = handle_renderer_lost;
	wl_signal_add(&server->renderer->events.lost, &server->renderer_lost);

	if (!wlr_renderer_init_wl_shm(server->renderer, server->wl_display)) {
		wlr_log(WLR_ERROR, "Failed to initialize shared memory pool");
		exit(EXIT_FAILURE);
	}

	if (wlr_renderer_get_texture_formats(
			server->renderer, WLR_BUFFER_CAP_DMABUF)) {
		if (wlr_renderer_get_drm_fd(server->renderer) >= 0) {
			wlr_drm_create(server->wl_display, server->renderer);
		}
		server->linux_dmabuf = wlr_linux_dmabuf_v1_create_with_renderer(
			server->wl_display,
			LAB_WLR_LINUX_DMABUF_VERSION,
			server->renderer);
		if (server->linux_dmabuf) {
			wlr_linux_dmabuf_v1_set_check_dmabuf_callback(
				server->linux_dmabuf, handle_check_dmabuf, server);
		}
	} else {
		wlr_log(WLR_DEBUG, "unable to initialize dmabuf");
	}

	/*
	 * Autocreates an allocator for us. The allocator is the bridge between
	 * the renderer and the backend. It handles the buffer creation,
	 * allowing wlroots to render onto the screen
	 */
#if HAVE_SCENEFX
	if (server->fx_renderer && wex_test_vgem()) {
		/*
		 * TEST ONLY: when using SceneFX headless on Mesa surfaceless / vgem,
		 * wlr_allocator_autocreate reopens the DRM fd as a render node
		 * (renderD128). In vgem, DRM_IOCTL_MODE_CREATE_DUMB is denied on
		 * render nodes. Using the primary node (/dev/dri/card0) allows
		 * dumb buffer creation and PRIME export to succeed.
		 */
		int card_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		if (card_fd >= 0) {
			server->allocator = wlr_gbm_allocator_create(card_fd);
			if (server->allocator) {
				wlr_log(WLR_INFO, "Created GBM allocator with /dev/dri/card0");
			} else {
				close(card_fd);
			}
		}
	}
#endif
	if (!server->allocator) {
		server->allocator = wlr_allocator_autocreate(
			server->backend, server->renderer);
	}
	if (!server->allocator) {
		wlr_log(WLR_ERROR, "unable to create allocator");
		exit(EXIT_FAILURE);
	}

	wl_list_init(&server->views);
	wl_list_init(&server->unmanaged_surfaces);

	server->ssd_hover_state = ssd_hover_state_new();

	server->scene = wlr_scene_create();
	if (!server->scene) {
		wlr_log(WLR_ERROR, "unable to create scene");
		exit(EXIT_FAILURE);
	}
	server->direct_scanout_enabled = server->scene->direct_scanout;

	/*
	 * The order in which the scene-trees below are created determines the
	 * z-order for nodes which cover the whole work-area.  For per-output
	 * scene-trees, see new_output_notify() in src/output.c
	 *
	 * | Type              | Scene Tree       | Per Output | Example
	 * | ----------------- | ---------------- | ---------- | -------
	 * | ext-session       | lock-screen      | Yes        | swaylock
	 * | osd               | osd_tree         | Yes        |
	 * | compositor-menu   | menu_tree        | No         | root-menu
	 * | layer-shell       | layer-popups     | Yes        |
	 * | layer-shell       | overlay-layer    | Yes        |
	 * | layer-shell       | top-layer        | Yes        | waybar
	 * | xwayland-OR       | unmanaged        | No         | dmenu
	 * | xdg-popups        | xdg-popups       | No         |
	 * | toplevels windows | always-on-top    | No         |
	 * | toplevels windows | normal           | No         | firefox
	 * | toplevels windows | always-on-bottom | No         | pcmanfm-qt --desktop
	 * | layer-shell       | bottom-layer     | Yes        | waybar
	 * | layer-shell       | background-layer | Yes        | swaybg
	 */

	server->desktop_tree = wlr_scene_tree_create(&server->scene->tree);
	wlr_scene_node_lower_to_bottom(&server->desktop_tree->node);
	server->view_tree_always_on_bottom = wlr_scene_tree_create(&server->scene->tree);
	server->view_tree = wlr_scene_tree_create(&server->scene->tree);
	server->view_tree_always_on_top = wlr_scene_tree_create(&server->scene->tree);
	server->xdg_popup_tree = wlr_scene_tree_create(&server->scene->tree);
#if HAVE_XWAYLAND
	server->unmanaged_tree = wlr_scene_tree_create(&server->scene->tree);
#endif
	server->menu_tree = wlr_scene_tree_create(&server->scene->tree);

	workspaces_init(server);

	output_init(server);

	/*
	 * Create some hands-off wlroots interfaces. The compositor is
	 * necessary for clients to allocate surfaces and the data device
	 * manager handles the clipboard. Each of these wlroots interfaces has
	 * room for you to dig your fingers in and play with their behavior if
	 * you want.
	 */
	compositor = wlr_compositor_create(server->wl_display,
		LAB_WLR_COMPOSITOR_VERSION, server->renderer);
	if (!compositor) {
		wlr_log(WLR_ERROR, "unable to create the wlroots compositor");
		exit(EXIT_FAILURE);
	}
	wlr_subcompositor_create(server->wl_display);

	struct wlr_data_device_manager *device_manager = NULL;
	device_manager = wlr_data_device_manager_create(server->wl_display);
	if (!device_manager) {
		wlr_log(WLR_ERROR, "unable to create data device manager");
		exit(EXIT_FAILURE);
	}

	/*
	 * Empirically, primary selection doesn't work with Gtk apps unless the
	 * device manager is one of the earliest globals to be advertised. All
	 * credit to Wayfire for discovering this, though their symptoms
	 * (crash) are not the same as ours (silently does nothing). When adding
	 * more globals above this line it would be as well to check that
	 * middle-button paste still works with any Gtk app of your choice
	 *
	 * https://wayfire.org/2020/08/04/Wayfire-0-5.html
	 */
	wlr_primary_selection_v1_device_manager_create(server->wl_display);

	server->input_method_manager = wlr_input_method_manager_v2_create(
		server->wl_display);
	server->text_input_manager = wlr_text_input_manager_v3_create(
		server->wl_display);
	seat_init(server);
	xdg_shell_init(server);
	kde_server_decoration_init(server);
	xdg_server_decoration_init(server);

	struct wlr_presentation *presentation =
		wlr_presentation_create(server->wl_display, server->backend);
	if (!presentation) {
		wlr_log(WLR_ERROR, "unable to create presentation interface");
		exit(EXIT_FAILURE);
	}
	if (server->linux_dmabuf) {
		wlr_scene_set_linux_dmabuf_v1(server->scene, server->linux_dmabuf);
	}

	server->export_dmabuf_manager =
		wlr_export_dmabuf_manager_v1_create(server->wl_display);
	server->screencopy_manager =
		wlr_screencopy_manager_v1_create(server->wl_display);
	wlr_data_control_manager_v1_create(server->wl_display);
	server->security_context_manager_v1 =
		wlr_security_context_manager_v1_create(server->wl_display);
	server->content_type_manager_v1 =
		wlr_content_type_manager_v1_create(server->wl_display, 1);
	wlr_viewporter_create(server->wl_display);
	wlr_single_pixel_buffer_manager_v1_create(server->wl_display);
	wlr_fractional_scale_manager_v1_create(server->wl_display,
		LAB_WLR_FRACTIONAL_SCALE_V1_VERSION);

	idle_manager_create(server->wl_display, server->seat.seat);

	server->relative_pointer_manager = wlr_relative_pointer_manager_v1_create(
		server->wl_display);
	server->constraints = wlr_pointer_constraints_v1_create(
		server->wl_display);

	server->new_constraint.notify = create_constraint;
	wl_signal_add(&server->constraints->events.new_constraint,
		&server->new_constraint);

	server->foreign_toplevel_manager =
		wlr_foreign_toplevel_manager_v1_create(server->wl_display);

	server->foreign_toplevel_list =
		wlr_ext_foreign_toplevel_list_v1_create(
			server->wl_display, EXT_FOREIGN_TOPLEVEL_LIST_VERSION);

	session_lock_init(server);

	server->drm_lease_manager = wlr_drm_lease_v1_manager_create(
		server->wl_display, server->backend);
	if (server->drm_lease_manager) {
		server->drm_lease_request.notify = handle_drm_lease_request;
		wl_signal_add(&server->drm_lease_manager->events.request,
				&server->drm_lease_request);
	} else {
		wlr_log(WLR_DEBUG, "Failed to create wlr_drm_lease_device_v1");
		wlr_log(WLR_INFO, "VR will not be available");
	}

	server->output_power_manager_v1 =
		wlr_output_power_manager_v1_create(server->wl_display);
	server->output_power_manager_set_mode.notify =
		handle_output_power_manager_set_mode;
	wl_signal_add(&server->output_power_manager_v1->events.set_mode,
		&server->output_power_manager_set_mode);

	server->tearing_control = wlr_tearing_control_manager_v1_create(server->wl_display, 1);
	server->tearing_new_object.notify = new_tearing_hint;
	wl_signal_add(&server->tearing_control->events.new_object, &server->tearing_new_object);

	server->tablet_manager = wlr_tablet_v2_create(server->wl_display);

	layers_init(server);
	lab_zone_manager_init(server);
	wex_window_manager_init(server);
	wex_exclusive_init(server);
	server->alpha_modifier = wlr_alpha_modifier_v1_create(server->wl_display);
	lab_pointer_warp_manager_init(server);
	lab_toplevel_icon_init(server);

	/* These get cleaned up automatically on display destroy */
	struct wlr_xdg_foreign_registry *registry =
		wlr_xdg_foreign_registry_create(server->wl_display);
	wlr_xdg_foreign_v1_create(server->wl_display, registry);
	wlr_xdg_foreign_v2_create(server->wl_display, registry);

#if HAVE_LIBSFDO
	desktop_entry_init(server);
#endif

#if HAVE_XWAYLAND
	xwayland_server_init(server, compositor);
#endif
}

void
server_start(struct server *server)
{
	/* Add a Unix socket to the Wayland display. */
	const char *socket = wl_display_add_socket_auto(server->wl_display);
	if (!socket) {
		wlr_log_errno(WLR_ERROR, "unable to open wayland socket");
		exit(EXIT_FAILURE);
	}
	server->wex_native_socket_name = socket;

	const char *wex_sock = getenv("WEX_SHELL_SOCKET");
	if (!wex_sock) {
		wex_sock = "wex-shell-0";
	}
	if (wl_display_add_socket(server->wl_display, wex_sock) == 0) {
		server->wex_socket_name = strdup(wex_sock);
		wlr_log(WLR_INFO, "opened privileged wex-shell socket: %s", wex_sock);
	} else {
		wlr_log_errno(WLR_ERROR, "unable to open wex-shell socket %s", wex_sock);
	}

	/*
	 * Start the backend. This will enumerate outputs and inputs, become
	 * the DRM master, etc
	 */
	if (!wlr_backend_start(server->backend)) {
		wlr_log(WLR_ERROR, "unable to start the wlroots backend");
		exit(EXIT_FAILURE);
	}

	/* Potentially set up the initial fallback output */
	output_virtual_update_fallback(server);

	if (setenv("WAYLAND_DISPLAY", socket, true) < 0) {
		wlr_log_errno(WLR_ERROR, "unable to set WAYLAND_DISPLAY");
	} else {
		wlr_log(WLR_DEBUG, "WAYLAND_DISPLAY=%s", socket);
	}
}

void
server_finish(struct server *server)
{
#if HAVE_XWAYLAND
	xwayland_server_finish(server);
#endif
#if HAVE_LIBSFDO
	desktop_entry_finish(server);
#endif
	if (sighup_source) {
		wl_event_source_remove(sighup_source);
	}
	wl_display_destroy_clients(server->wl_display);
	wex_exclusive_finish(server);
	/* a signal of the backend, which is gone after the next line */
	wl_list_remove(&server->seat.new_input.link);
	wlr_backend_destroy(server->backend);
	wlr_allocator_destroy(server->allocator);
	wlr_renderer_destroy(server->renderer);
	seat_finish(server);
	workspaces_destroy(server);
	wlr_scene_node_destroy(&server->scene->tree.node);
	wl_display_destroy(server->wl_display);
	free(server->ssd_hover_state);
}
