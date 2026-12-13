/*
 * Text input for input methods (Chinese, Japanese, Korean... through fcitx5
 * or IBus as Wayland input methods): text-input-v3 on the program side,
 * input-method-v2 on the input method side, and this relay in between.
 *
 * The program with the keyboard tells us (text-input) where text goes; the
 * input method gets activated, may grab the keyboard, and sends back
 * pre-edit text and committed text that we pass to the program. Candidate
 * popups of the input method are not shown yet.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_input_method_v2.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_text_input_v3.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/util/log.h>
#include "server.h"

struct relay {
	struct pc_server *server;
	struct wl_list text_inputs;   /* struct ti.link */
	struct wlr_text_input_manager_v3 *ti_mgr;
	struct wlr_input_method_manager_v2 *im_mgr;
	struct wlr_input_method_v2 *im;
	struct wlr_input_method_keyboard_grab_v2 *grab;
	struct wl_listener new_text_input, new_input_method;
	struct wl_listener im_commit, im_grab, im_destroy, grab_destroy;
};

struct ti {
	struct wl_list link;
	struct relay *relay;
	struct wlr_text_input_v3 *input;
	struct wl_listener enable, commit, disable, destroy;
};

static struct ti *active_ti(struct relay *r)
{
	struct ti *t;
	wl_list_for_each(t, &r->text_inputs, link) {
		if (t->input->focused_surface && t->input->current_enabled) {
			return t;
		}
	}
	return NULL;
}

static void send_state(struct relay *r, struct wlr_text_input_v3 *in)
{
	struct wlr_input_method_v2 *im = r->im;
	if (in->active_features & WLR_TEXT_INPUT_V3_FEATURE_SURROUNDING_TEXT) {
		wlr_input_method_v2_send_surrounding_text(im, in->current.surrounding.text,
			in->current.surrounding.cursor, in->current.surrounding.anchor);
	}
	wlr_input_method_v2_send_text_change_cause(im, in->current.text_change_cause);
	if (in->active_features & WLR_TEXT_INPUT_V3_FEATURE_CONTENT_TYPE) {
		wlr_input_method_v2_send_content_type(im, in->current.content_type.hint,
			in->current.content_type.purpose);
	}
	wlr_input_method_v2_send_done(im);
}

static void ti_enable(struct wl_listener *l, void *data)
{
	struct ti *t = wl_container_of(l, t, enable);
	struct relay *r = t->relay;
	if (!r->im) {
		return;
	}
	wlr_input_method_v2_send_activate(r->im);
	send_state(r, t->input);
}

static void ti_commit(struct wl_listener *l, void *data)
{
	struct ti *t = wl_container_of(l, t, commit);
	struct relay *r = t->relay;
	if (r->im && t->input->current_enabled) {
		send_state(r, t->input);
	}
}

static void ti_disable(struct wl_listener *l, void *data)
{
	struct ti *t = wl_container_of(l, t, disable);
	struct relay *r = t->relay;
	if (r->im) {
		wlr_input_method_v2_send_deactivate(r->im);
		wlr_input_method_v2_send_done(r->im);
	}
}

static void ti_destroy(struct wl_listener *l, void *data)
{
	struct ti *t = wl_container_of(l, t, destroy);
	if (t->input->current_enabled && t->relay->im) {
		wlr_input_method_v2_send_deactivate(t->relay->im);
		wlr_input_method_v2_send_done(t->relay->im);
	}
	wl_list_remove(&t->enable.link);
	wl_list_remove(&t->commit.link);
	wl_list_remove(&t->disable.link);
	wl_list_remove(&t->destroy.link);
	wl_list_remove(&t->link);
	free(t);
}

static void enter_if_focused(struct relay *r, struct ti *t)
{
	struct wlr_surface *focus = r->server->seat->keyboard_state.focused_surface;
	if (r->im && focus && !t->input->focused_surface &&
			wl_resource_get_client(t->input->resource) ==
			wl_resource_get_client(focus->resource)) {
		wlr_text_input_v3_send_enter(t->input, focus);
	}
}

static void new_text_input(struct wl_listener *l, void *data)
{
	struct relay *r = wl_container_of(l, r, new_text_input);
	struct wlr_text_input_v3 *in = data;
	if (in->seat != r->server->seat) {
		return;
	}
	struct ti *t = calloc(1, sizeof(*t));
	t->relay = r;
	t->input = in;
	t->enable.notify = ti_enable;
	wl_signal_add(&in->events.enable, &t->enable);
	t->commit.notify = ti_commit;
	wl_signal_add(&in->events.commit, &t->commit);
	t->disable.notify = ti_disable;
	wl_signal_add(&in->events.disable, &t->disable);
	t->destroy.notify = ti_destroy;
	wl_signal_add(&in->events.destroy, &t->destroy);
	wl_list_insert(&r->text_inputs, &t->link);
	enter_if_focused(r, t);
}

/* The keyboard moved to another surface. */
void pc_text_input_focus(struct pc_server *server, struct wlr_surface *surface)
{
	struct relay *r = server->text_input_relay;
	if (!r) {
		return;
	}
	struct ti *t;
	wl_list_for_each(t, &r->text_inputs, link) {
		if (t->input->focused_surface && t->input->focused_surface != surface) {
			if (t->input->current_enabled && r->im) {
				wlr_input_method_v2_send_deactivate(r->im);
				wlr_input_method_v2_send_done(r->im);
			}
			wlr_text_input_v3_send_leave(t->input);
		}
		if (surface) {
			enter_if_focused(r, t);
		}
	}
}

static void im_commit(struct wl_listener *l, void *data)
{
	struct relay *r = wl_container_of(l, r, im_commit);
	struct ti *t = active_ti(r);
	if (!t) {
		return;
	}
	struct wlr_input_method_v2_state *st = &r->im->current;
	if (st->preedit.text) {
		wlr_text_input_v3_send_preedit_string(t->input, st->preedit.text,
			st->preedit.cursor_begin, st->preedit.cursor_end);
	}
	if (st->commit_text) {
		wlr_text_input_v3_send_commit_string(t->input, st->commit_text);
	}
	if (st->delete.before_length || st->delete.after_length) {
		wlr_text_input_v3_send_delete_surrounding_text(t->input,
			st->delete.before_length, st->delete.after_length);
	}
	wlr_text_input_v3_send_done(t->input);
}

static void grab_destroy(struct wl_listener *l, void *data)
{
	struct relay *r = wl_container_of(l, r, grab_destroy);
	wl_list_remove(&r->grab_destroy.link);
	r->grab = NULL;
	/* the program gets the keyboard state back */
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(r->server->seat);
	if (kb) {
		wlr_seat_keyboard_notify_modifiers(r->server->seat, &kb->modifiers);
	}
}

static void im_grab(struct wl_listener *l, void *data)
{
	struct relay *r = wl_container_of(l, r, im_grab);
	struct wlr_input_method_keyboard_grab_v2 *grab = data;
	r->grab = grab;
	wlr_input_method_keyboard_grab_v2_set_keyboard(grab,
		wlr_seat_get_keyboard(r->server->seat));
	r->grab_destroy.notify = grab_destroy;
	wl_signal_add(&grab->events.destroy, &r->grab_destroy);
}

static void im_destroy(struct wl_listener *l, void *data)
{
	struct relay *r = wl_container_of(l, r, im_destroy);
	wl_list_remove(&r->im_commit.link);
	wl_list_remove(&r->im_grab.link);
	wl_list_remove(&r->im_destroy.link);
	r->im = NULL;
	struct ti *t;
	wl_list_for_each(t, &r->text_inputs, link) {
		if (t->input->focused_surface) {
			wlr_text_input_v3_send_leave(t->input);
		}
	}
}

static void new_input_method(struct wl_listener *l, void *data)
{
	struct relay *r = wl_container_of(l, r, new_input_method);
	struct wlr_input_method_v2 *im = data;
	if (im->seat != r->server->seat) {
		return;
	}
	if (r->im) {
		wlr_input_method_v2_send_unavailable(im);
		return;
	}
	r->im = im;
	r->im_commit.notify = im_commit;
	wl_signal_add(&im->events.commit, &r->im_commit);
	r->im_grab.notify = im_grab;
	wl_signal_add(&im->events.grab_keyboard, &r->im_grab);
	r->im_destroy.notify = im_destroy;
	wl_signal_add(&im->events.destroy, &r->im_destroy);
	struct ti *t;
	wl_list_for_each(t, &r->text_inputs, link) {
		enter_if_focused(r, t);
	}
}

/* A key while the input method grabs the keyboard: it goes there (unless it
 * comes from the input method's own virtual keyboard). */
bool pc_text_input_key(struct pc_server *server, struct wlr_keyboard *kb,
		uint32_t time, uint32_t key, uint32_t state)
{
	struct relay *r = server->text_input_relay;
	if (!r || !r->grab || server->locked) {
		return false;
	}
	struct wlr_virtual_keyboard_v1 *vk = wlr_input_device_get_virtual_keyboard(&kb->base);
	if (vk && wl_resource_get_client(vk->resource) ==
			wl_resource_get_client(r->grab->resource)) {
		return false;
	}
	wlr_input_method_keyboard_grab_v2_set_keyboard(r->grab, kb);
	wlr_input_method_keyboard_grab_v2_send_key(r->grab, time, key, state);
	return true;
}

bool pc_text_input_modifiers(struct pc_server *server, struct wlr_keyboard *kb)
{
	struct relay *r = server->text_input_relay;
	if (!r || !r->grab || server->locked) {
		return false;
	}
	struct wlr_virtual_keyboard_v1 *vk = wlr_input_device_get_virtual_keyboard(&kb->base);
	if (vk && wl_resource_get_client(vk->resource) ==
			wl_resource_get_client(r->grab->resource)) {
		return false;
	}
	wlr_input_method_keyboard_grab_v2_set_keyboard(r->grab, kb);
	wlr_input_method_keyboard_grab_v2_send_modifiers(r->grab, &kb->modifiers);
	return true;
}

void pc_text_input_init(struct pc_server *server)
{
	struct relay *r = calloc(1, sizeof(*r));
	r->server = server;
	wl_list_init(&r->text_inputs);
	r->ti_mgr = wlr_text_input_manager_v3_create(server->display);
	r->im_mgr = wlr_input_method_manager_v2_create(server->display);
	r->new_text_input.notify = new_text_input;
	wl_signal_add(&r->ti_mgr->events.text_input, &r->new_text_input);
	r->new_input_method.notify = new_input_method;
	wl_signal_add(&r->im_mgr->events.input_method, &r->new_input_method);
	server->text_input_relay = r;
}

void pc_text_input_finish(struct pc_server *server)
{
	struct relay *r = server->text_input_relay;
	if (!r) {
		return;
	}
	wl_list_remove(&r->new_text_input.link);
	wl_list_remove(&r->new_input_method.link);
	server->text_input_relay = NULL;
	free(r);
}
