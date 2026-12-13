/* Finding the sound devices: ALSA cards and their PCM devices become
 * outputs and inputs; plugging in or removing one (USB headset) and jack
 * changes (headphones, HDMI monitor) are noticed through inotify on
 * /dev/snd and ALSA control events.
 *
 * Choosing what's what:
 *   USB audio            priority 300 (headsets, docks)
 *   analog (speakers)    priority 200
 *   HDMI/DisplayPort     priority 100, listed only with a monitor connected
 *                        (when the card reports it)
 *   S/PDIF "Digital"     priority 50
 * A device plugged in while running becomes the default output, like on
 * Windows; when it goes, the user's saved choice (or the best) returns. */
#include "core.h"

#include <alsa/asoundlib.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

typedef struct card_ctl {
	struct card_ctl *next;
	int card;
	snd_ctl_t *ctl;
	bool mixer_done[2];
	bool seen;
} card_ctl;

static card_ctl *ctls;
static int inotify_fd = -1;

static card_ctl *ctl_get(int card)
{
	for (card_ctl *c = ctls; c; c = c->next)
		if (c->card == card)
			return c;
	char hw[32];
	snprintf(hw, sizeof(hw), "hw:%d", card);
	snd_ctl_t *ctl;
	if (snd_ctl_open(&ctl, hw, SND_CTL_NONBLOCK) < 0)
		return NULL;
	snd_ctl_subscribe_events(ctl, 1);
	card_ctl *c = xcalloc(1, sizeof(*c));
	c->card = card;
	c->ctl = ctl;
	c->next = ctls;
	ctls = c;
	return c;
}

static void ctl_drop_unseen(void)
{
	for (card_ctl **pp = &ctls; *pp;) {
		card_ctl *c = *pp;
		if (c->seen) {
			pp = &c->next;
			continue;
		}
		*pp = c->next;
		snd_ctl_close(c->ctl);
		free(c);
	}
}

/* value of a "... Jack" control: 1 plugged, 0 not, -1 no such control */
static int jack(snd_ctl_t *ctl, const char *name)
{
	snd_ctl_elem_value_t *v;
	snd_ctl_elem_value_alloca(&v);
	snd_ctl_elem_value_set_interface(v, SND_CTL_ELEM_IFACE_CARD);
	snd_ctl_elem_value_set_name(v, name);
	if (snd_ctl_elem_read(ctl, v) < 0)
		return -1;
	return snd_ctl_elem_value_get_boolean(v, 0) ? 1 : 0;
}

static void card_bus(int card, char *bus, size_t n)
{
	char path[128], link[512];
	snprintf(path, sizeof(path), "/sys/class/sound/card%d/device/subsystem", card);
	ssize_t k = readlink(path, link, sizeof(link) - 1);
	snprintf(bus, n, "%s", "pci");
	if (k > 0) {
		link[k] = 0;
		snprintf(bus, n, "%s", basename(link));
	}
}

static void sanitize(char *s)
{
	for (; *s; s++)
		if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') ||
		      *s == '-' || *s == '_' || *s == '.'))
			*s = '_';
}

static void set_ports(port *ports, unsigned *nports, unsigned *active, int hp, bool capture)
{
	unsigned old_n = *nports;
	for (unsigned i = 0; i < old_n; i++) {
		free(ports[i].name);
		free(ports[i].desc);
	}
	*nports = 0;
	if (hp < 0)
		return;
	if (!capture) {
		ports[0] = (port){xstrdup("analog-output-speaker"), xstrdup("Speakers"), 10000, AVAIL_UNKNOWN};
		ports[1] = (port){xstrdup("analog-output-headphones"), xstrdup("Headphones"), 9900,
				  hp ? AVAIL_YES : AVAIL_NO};
	} else {
		ports[0] = (port){xstrdup("analog-input-internal-mic"), xstrdup("Internal Microphone"), 8900,
				  AVAIL_UNKNOWN};
		ports[1] = (port){xstrdup("analog-input-mic"), xstrdup("Microphone"), 8700,
				  hp ? AVAIL_YES : AVAIL_NO};
	}
	*nports = 2;
	*active = hp ? 1 : 0;
}

typedef struct found {
	char name[160], desc[200], target[96], bus[32], kind[16];
	int priority, card, hp;
	bool capture;
} found;

static void add_props(proplist *p, const found *f, const char *card_name)
{
	char num[16];
	snprintf(num, sizeof(num), "%d", f->card);
	pl_sets(p, "alsa.card", num);
	pl_sets(p, "alsa.card_name", card_name);
	pl_sets(p, "device.bus", f->bus);
	pl_sets(p, "device.form_factor", !strcmp(f->bus, "usb") ? "headset" :
		f->capture ? "microphone" : !strcmp(f->kind, "hdmi") ? "tv" : "internal");
	pl_sets(p, "device.icon_name", !strcmp(f->bus, "usb") ? "audio-headset" :
		f->capture ? "audio-input-microphone" : "audio-card");
	pl_sets(p, "portals.kind", f->kind);
}

static bool apply_found(const found *f, const char *card_name, sink **new_sink, source **new_source)
{
	if (!f->capture) {
		sink *s = sink_find(INVALID_INDEX, f->name);
		bool fresh = !s;
		if (fresh) {
			s = sink_new(f->name, f->desc, DEV_ALSA, f->target, f->priority);
			s->card = f->card;
			add_props(&s->props, f, card_name);
			*new_sink = s;
		}
		s->present = true;
		unsigned old_active = s->active_port, old_n = s->nports;
		uint32_t old_avail = old_n > 1 ? s->ports[1].available : 0;
		set_ports(s->ports, &s->nports, &s->active_port, f->hp, false);
		if (!fresh && (old_n != s->nports || old_active != s->active_port ||
			       (s->nports > 1 && old_avail != s->ports[1].available)))
			notify(EV_SINK, EV_CHANGE, s->index);
		return fresh;
	}
	source *s = source_find(INVALID_INDEX, f->name);
	bool fresh = !s;
	if (fresh) {
		s = source_new(f->name, f->desc, DEV_ALSA, f->target, f->priority);
		s->card = f->card;
		add_props(&s->props, f, card_name);
		*new_source = s;
	}
	s->present = true;
	unsigned old_active = s->active_port;
	set_ports(s->ports, &s->nports, &s->active_port, f->hp, true);
	if (!fresh && old_active != s->active_port)
		notify(EV_SOURCE, EV_CHANGE, s->index);
	return fresh;
}

static void scan_card(int card, sink **new_sink, source **new_source)
{
	card_ctl *cc = ctl_get(card);
	if (!cc)
		return;
	cc->seen = true;
	snd_ctl_card_info_t *info;
	snd_ctl_card_info_alloca(&info);
	if (snd_ctl_card_info(cc->ctl, info) < 0)
		return;
	char id[64], card_name[96], bus[32];
	snprintf(id, sizeof(id), "%s", snd_ctl_card_info_get_id(info));
	snprintf(card_name, sizeof(card_name), "%s", snd_ctl_card_info_get_name(info));
	sanitize(id);
	card_bus(card, bus, sizeof(bus));
	bool usb = !strcmp(bus, "usb") || !strcmp(snd_ctl_card_info_get_driver(info), "USB-Audio");
	if (usb)
		snprintf(bus, sizeof(bus), "usb");
	int hp = jack(cc->ctl, "Headphone Jack");
	if (hp < 0)
		hp = jack(cc->ctl, "Front Headphone Jack");
	int mic = jack(cc->ctl, "Mic Jack");
	if (mic < 0)
		mic = jack(cc->ctl, "Front Mic Jack");
	int analog_out = 0, analog_in = 0;

	snd_pcm_info_t *pi;
	snd_pcm_info_alloca(&pi);
	for (int dev = -1; snd_ctl_pcm_next_device(cc->ctl, &dev) == 0 && dev >= 0;) {
		for (int dir = 0; dir < 2; dir++) {
			bool capture = dir == 1;
			snd_pcm_info_set_device(pi, (unsigned)dev);
			snd_pcm_info_set_subdevice(pi, 0);
			snd_pcm_info_set_stream(pi, capture ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK);
			if (snd_ctl_pcm_info(cc->ctl, pi) < 0)
				continue;
			const char *pname = snd_pcm_info_get_name(pi);
			bool hdmi = strstr(pname, "HDMI") || strstr(pname, "DisplayPort");
			bool digital = !hdmi && (strstr(pname, "Digital") || strstr(pname, "IEC958") ||
						 strstr(pname, "S/PDIF"));
			found f = {.card = card, .capture = capture, .hp = -1};
			snprintf(f.bus, sizeof(f.bus), "%s", bus);
			snprintf(f.target, sizeof(f.target), "plughw:CARD=%s,DEV=%d", id, dev);
			if (capture) {
				if (hdmi || digital)
					continue;
				f.priority = (usb ? 300 : 200) - dev;
				f.hp = mic;
				snprintf(f.kind, sizeof(f.kind), "analog");
				snprintf(f.name, sizeof(f.name), "alsa_input.%s-%s.analog-stereo", bus, id);
				if (analog_in)
					snprintf(f.name + strlen(f.name), sizeof(f.name) - strlen(f.name), "-%d", dev);
				snprintf(f.desc, sizeof(f.desc), usb ? "%s" : "Microphone (%s)", card_name);
				analog_in++;
			} else if (hdmi) {
				char jn[64];
				snprintf(jn, sizeof(jn), "HDMI/DP,pcm=%d Jack", dev);
				if (jack(cc->ctl, jn) == 0)
					continue;          /* nothing connected to this one */
				f.priority = 100 - dev;
				snprintf(f.kind, sizeof(f.kind), "hdmi");
				snprintf(f.name, sizeof(f.name), "alsa_output.%s-%s.hdmi-stereo-%d", bus, id, dev);
				snprintf(f.desc, sizeof(f.desc), "%s (%s)", pname, card_name);
			} else if (digital) {
				f.priority = 50 - dev;
				snprintf(f.kind, sizeof(f.kind), "digital");
				snprintf(f.name, sizeof(f.name), "alsa_output.%s-%s.iec958-stereo-%d", bus, id, dev);
				snprintf(f.desc, sizeof(f.desc), "Digital Output (%s)", card_name);
			} else {
				f.priority = (usb ? 300 : 200) - dev;
				f.hp = usb ? -1 : hp;
				snprintf(f.kind, sizeof(f.kind), "analog");
				snprintf(f.name, sizeof(f.name), "alsa_output.%s-%s.analog-stereo", bus, id);
				if (analog_out)
					snprintf(f.name + strlen(f.name), sizeof(f.name) - strlen(f.name), "-%d", dev);
				snprintf(f.desc, sizeof(f.desc), usb ? "%s" : "Speakers (%s)", card_name);
				analog_out++;
			}
			apply_found(&f, card_name, new_sink, new_source);
		}
	}
}

static void watch_dev_snd(void)
{
	if (inotify_fd >= 0)
		return;
	inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (inotify_fd < 0)
		return;
	if (inotify_add_watch(inotify_fd, "/dev/snd", IN_CREATE | IN_DELETE | IN_ATTRIB) < 0) {
		LOG_D("no /dev/snd to watch");
		close(inotify_fd);
		inotify_fd = -1;
	}
}

void cards_scan(void)
{
	watch_dev_snd();
	for (sink *s = C.sinks; s; s = s->next)
		if (s->dev.kind == DEV_ALSA)
			s->present = false;
	for (source *s = C.sources; s; s = s->next)
		if (s->dev.kind == DEV_ALSA)
			s->present = false;
	for (card_ctl *c = ctls; c; c = c->next)
		c->seen = false;

	sink *new_sink = NULL;
	source *new_source = NULL;
	for (int card = -1; snd_card_next(&card) == 0 && card >= 0;)
		scan_card(card, &new_sink, &new_source);
	ctl_drop_unseen();

	for (sink *s = C.sinks, *n; s; s = n) {
		n = s->next;
		if (s->dev.kind == DEV_ALSA && !s->present)
			sink_remove(s);
	}
	for (source *s = C.sources, *n; s; s = n) {
		n = s->next;
		if (s->dev.kind == DEV_ALSA && !s->present)
			source_remove(s);
	}
	/* "Dummy Output" exactly when there is nothing else */
	sink *dummy = sink_find(INVALID_INDEX, "auto_null");
	bool real = false;
	for (sink *s = C.sinks; s; s = s->next)
		real |= s != dummy;
	if (!real && !dummy) {
		sink_new("auto_null", "Dummy Output", DEV_NULL, NULL, 0);
	} else if (real && dummy) {
		sink_remove(dummy);
	}
	/* a USB headset plugged in while running becomes the default (not an
	 * HDMI monitor being switched on) */
	const char *bus;
	if (new_sink && C.started && (bus = pl_gets(&new_sink->props, "device.bus")) && !strcmp(bus, "usb")) {
		LOG_I("new output %s: making it the default", new_sink->name);
		set_default_sink(new_sink, false);
	}
	if (new_source && C.started && (bus = pl_gets(&new_source->props, "device.bus")) && !strcmp(bus, "usb"))
		set_default_source(new_source, false);
	/* the monitor was only standing in until a real input showed up */
	if (new_source && C.default_source && C.default_source->monitor_of)
		set_default_source(new_source, false);
	pick_defaults();
}

int cards_pollfds(struct pollfd *pfd, int max)
{
	int n = 0;
	if (inotify_fd >= 0 && n < max)
		pfd[n++] = (struct pollfd){.fd = inotify_fd, .events = POLLIN};
	for (card_ctl *c = ctls; c && n < max; c = c->next) {
		if (snd_ctl_poll_descriptors_count(c->ctl) != 1)
			continue;
		snd_ctl_poll_descriptors(c->ctl, &pfd[n], 1);
		n++;
	}
	return n;
}

void cards_dispatch(struct pollfd *pfd, int n)
{
	int i = 0;
	if (inotify_fd >= 0 && i < n) {
		if (pfd[i].revents) {
			char buf[4096];
			while (read(inotify_fd, buf, sizeof(buf)) > 0)
				;
			C.rescan_at = now_us() + 500000;   /* let udev set permissions first */
		}
		i++;
	}
	for (card_ctl *c = ctls; c && i < n; c = c->next) {
		if (snd_ctl_poll_descriptors_count(c->ctl) != 1)
			continue;
		if (pfd[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
			C.rescan_at = now_us() + 300000;
		} else if (pfd[i].revents) {
			snd_ctl_event_t *ev;
			snd_ctl_event_alloca(&ev);
			while (snd_ctl_read(c->ctl, ev) > 0) {
				if (snd_ctl_event_get_type(ev) == SND_CTL_EVENT_ELEM &&
				    snd_ctl_event_elem_get_interface(ev) == SND_CTL_ELEM_IFACE_CARD &&
				    strstr(snd_ctl_event_elem_get_name(ev), "Jack"))
					C.rescan_at = now_us();
			}
		}
		i++;
	}
}

/* Hardware volume at 0 dB (or its top) and unmuted: our volume is in
 * software, like PipeWire's for most devices. Done once per card. */
void cards_prepare_mixer(int card, bool capture)
{
	card_ctl *cc = ctl_get(card);
	if (!cc || cc->mixer_done[capture])
		return;
	cc->mixer_done[capture] = true;
	static const char *const play[] = {"Master", "PCM", "Speaker", "Headphone", "Front",
					   "Surround", "Center", "LFE", "Side", "Headset"};
	snd_mixer_t *m;
	char hw[32];
	snprintf(hw, sizeof(hw), "hw:%d", card);
	if (snd_mixer_open(&m, 0) < 0)
		return;
	if (snd_mixer_attach(m, hw) < 0 || snd_mixer_selem_register(m, NULL, NULL) < 0 ||
	    snd_mixer_load(m) < 0) {
		snd_mixer_close(m);
		return;
	}
	for (snd_mixer_elem_t *e = snd_mixer_first_elem(m); e; e = snd_mixer_elem_next(e)) {
		const char *name = snd_mixer_selem_get_name(e);
		if (!capture) {
			bool ours = false;
			for (size_t i = 0; i < ARRAY_LEN(play); i++)
				ours |= !strcmp(name, play[i]);
			if (!ours)
				continue;
			if (snd_mixer_selem_has_playback_switch(e))
				snd_mixer_selem_set_playback_switch_all(e, 1);
			if (snd_mixer_selem_has_playback_volume(e)) {
				long lo, hi;
				if (snd_mixer_selem_get_playback_dB_range(e, &lo, &hi) == 0 && hi > lo)
					snd_mixer_selem_set_playback_dB_all(e, hi < 0 ? hi : 0, -1);
				else if (snd_mixer_selem_get_playback_volume_range(e, &lo, &hi) == 0)
					snd_mixer_selem_set_playback_volume_all(e, hi);
			}
			LOG_D("card %d: %s on at 0 dB", card, name);
		} else if (!strcmp(name, "Capture") || !strcmp(name, "Mic") || !strcmp(name, "Headset")) {
			if (snd_mixer_selem_has_capture_switch(e))
				snd_mixer_selem_set_capture_switch_all(e, 1);
		}
	}
	snd_mixer_close(m);
}

void cards_close(void)
{
	for (card_ctl *c = ctls; c; c = c->next)
		c->seen = false;
	ctl_drop_unseen();
	if (inotify_fd >= 0)
		close(inotify_fd);
	inotify_fd = -1;
}
