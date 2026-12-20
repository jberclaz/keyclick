// SPDX-License-Identifier: MIT
/*
 * keyclick — play a soft click on every physical key press (X11 and Wayland).
 *
 * Two ways to see key presses:
 *  - X11: XInput2 raw key events on the root window. The virtual XTEST keyboard (synthetic
 *    input, e.g. on-screen keyboards) and "gpio-keys" (tablet buttons) are ignored; the
 *    device list is refreshed whenever devices are added or removed.
 *  - evdev (Wayland, where a client cannot see other clients' keys): every keyboard node in
 *    /dev/input this user may open (normally none: a udev rule has to give the seat user
 *    access to the keyboard, see README.md). Nodes are re-scanned when /dev/input changes,
 *    so keyboard hotplug works. Only "a key went down" is used: the key code is looked at only
 *    to skip mouse buttons, and never stored or printed.
 * The evdev path is used when WAYLAND_DISPLAY is set; KEYCLICK_BACKEND=x11|evdev overrides.
 *
 * The click is generated once, uploaded into PulseAudio's sample cache and played per press
 * with pa_context_play_sample(): no stream that can run dry and swallow short clicks, no
 * per-key process. A new short-lived stream per click starts at once, about 10 ms after the
 * key press here; a single long-lived stream measured 20-160 ms, or several times more
 * PulseAudio CPU for a short buffer. The click has media role "animation", so it is mixed
 * in with music instead of ducking it. An idle playback stream (never written to) keeps
 * the sink from being suspended between keys, which would delay the first click after a pause. It is only
 * uncorked while typing: on a key press, until KEYCLICK_AWAKE seconds after the last
 * one; then it is corked again, so PulseAudio can suspend the sink (codec, amplifier
 * and DMA off) and neither PulseAudio nor keyclick uses any CPU while nobody types.
 *
 * Environment: KEYCLICK_BACKEND (x11 or evdev), KEYCLICK_VOLUME (0.0-1.0, default 0.4), KEYCLICK_FREQ (Hz, default 750),
 *              KEYCLICK_AWAKE (seconds the sink is kept awake after a key press, default 30;
 *              negative = always),
 *              KEYCLICK_DEBUG=1 prints a running press count (no key codes) to stderr.
 *
 * Build: make (or: cc -O2 keyclick.c -o keyclick $(pkg-config --cflags --libs x11 xi libpulse) -lm)
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/input.h>

#include <X11/Xlib.h>
#include <X11/extensions/XInput2.h>
#include <pulse/pulseaudio.h>

#define RATE        22050
#define CLICK_MS    18
#define SAMPLE_NAME "keyclick"
#define MAX_DEVICES 256

static pa_threaded_mainloop *ml;
static pa_context *ctx;
static unsigned char ignored[MAX_DEVICES];
static pa_stream *keep;              /* keep-alive stream, uncorked only while typing */
static pa_proplist *click_props;      /* media.role=animation, for upload and play */
static int keep_awake;               /* 1 = uncorked */
static long awake_ms = 30000;        /* < 0: never cork */
static long long awake_until;        /* CLOCK_MONOTONIC ms */
static int debug;

static void die(const char *msg)
{
	fprintf(stderr, "keyclick: %s\n", msg);
	exit(1);
}

static double env_double(const char *name, double def)
{
	const char *s = getenv(name);
	return (s && *s) ? atof(s) : def;
}

/* 18 ms "tock": a decaying sine plus a short burst of noise for the attack. */
static int16_t *make_click(size_t *frames, double vol, double freq)
{
	size_t n = RATE * CLICK_MS / 1000;
	int16_t *pcm = malloc(n * sizeof(*pcm));
	uint32_t seed = 1;

	if (!pcm)
		die("out of memory");
	for (size_t i = 0; i < n; i++) {
		double t = (double)i / RATE;
		double noise;
		double v;

		seed = seed * 1103515245u + 12345u;
		noise = ((seed >> 16) & 0x7fff) / 16383.5 - 1.0;
		v = 0.8 * sin(2 * M_PI * freq * t) + 0.2 * noise * exp(-t * 2500);
		v *= exp(-t * 320) * vol;
		if (v > 1.0)
			v = 1.0;
		if (v < -1.0)
			v = -1.0;
		pcm[i] = (int16_t)lrint(v * 32767);
	}
	*frames = n;
	return pcm;
}

static void state_cb(pa_context *c, void *u)
{
	(void)c; (void)u;
	pa_threaded_mainloop_signal(ml, 0);
}

static void stream_state_cb(pa_stream *s, void *u)
{
	(void)s; (void)u;
	pa_threaded_mainloop_signal(ml, 0);
}

/* Wait (mainloop locked) until a stream leaves the "creating" states. */
static pa_stream_state_t wait_stream(pa_stream *s)
{
	for (;;) {
		pa_stream_state_t st = pa_stream_get_state(s);

		if (st != PA_STREAM_UNCONNECTED && st != PA_STREAM_CREATING)
			return st;
		pa_threaded_mainloop_wait(ml);
	}
}

static void pulse_setup(const int16_t *pcm, size_t frames)
{
	const pa_sample_spec ss = { .format = PA_SAMPLE_S16LE, .rate = RATE, .channels = 1 };
	size_t bytes = frames * sizeof(*pcm);
	pa_stream *up;

	ml = pa_threaded_mainloop_new();
	if (!ml)
		die("pa_threaded_mainloop_new failed");
	ctx = pa_context_new(pa_threaded_mainloop_get_api(ml), "keyclick");
	if (!ctx)
		die("pa_context_new failed");
	pa_context_set_state_callback(ctx, state_cb, NULL);
	if (pa_threaded_mainloop_start(ml) < 0)
		die("cannot start PulseAudio mainloop");

	pa_threaded_mainloop_lock(ml);
	if (pa_context_connect(ctx, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0)
		die("cannot connect to PulseAudio");
	for (;;) {
		pa_context_state_t st = pa_context_get_state(ctx);

		if (st == PA_CONTEXT_READY)
			break;
		if (!PA_CONTEXT_IS_GOOD(st))
			die("PulseAudio connection failed");
		pa_threaded_mainloop_wait(ml);
	}

	/* Upload the click into the sample cache. PulseAudio gives cached samples the media role
	 * "event", and postmarketOS (module-role-ducking) turns music down by 20 dB while an
	 * "event" plays: every click would interrupt the music. "animation" is not ducked
	 * against and does not trigger ducking. Set on the upload and on each play. */
	click_props = pa_proplist_new();
	if (!click_props)
		die("pa_proplist_new failed");
	pa_proplist_sets(click_props, PA_PROP_MEDIA_ROLE, "animation");
	up = pa_stream_new_with_proplist(ctx, SAMPLE_NAME, &ss, NULL, click_props);
	if (!up)
		die("pa_stream_new (upload) failed");
	pa_stream_set_state_callback(up, stream_state_cb, NULL);
	if (pa_stream_connect_upload(up, bytes) < 0 || wait_stream(up) != PA_STREAM_READY)
		die("cannot start sample upload");
	if (pa_stream_write(up, pcm, bytes, NULL, 0, PA_SEEK_RELATIVE) < 0 ||
	    pa_stream_finish_upload(up) < 0)
		die("sample upload failed");
	while (pa_stream_get_state(up) == PA_STREAM_READY)
		pa_threaded_mainloop_wait(ml);
	if (pa_stream_get_state(up) != PA_STREAM_TERMINATED)
		die("sample upload did not complete");
	pa_stream_unref(up);

	/* Idle playback stream: never written to; while uncorked it keeps the sink awake.
	 * It starts corked (a corked stream does not stop module-suspend-on-idle). */
	keep = pa_stream_new(ctx, "Key click (keep-alive)", &ss, NULL);
	if (!keep)
		die("pa_stream_new (keep-alive) failed");
	pa_stream_set_state_callback(keep, stream_state_cb, NULL);
	if (pa_stream_connect_playback(keep, NULL, NULL,
				       awake_ms < 0 ? PA_STREAM_NOFLAGS : PA_STREAM_START_CORKED,
				       NULL, NULL) < 0 ||
	    wait_stream(keep) != PA_STREAM_READY)
		die("cannot open keep-alive stream");
	keep_awake = awake_ms < 0;

	pa_threaded_mainloop_unlock(ml);
}

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* Cork (awake = 0) or uncork (1) the keep-alive stream; mainloop locked. Asynchronous. */
static void set_awake(int awake)
{
	pa_operation *op = pa_stream_cork(keep, !awake, NULL, NULL);

	if (op)
		pa_operation_unref(op);
	keep_awake = awake;
	if (debug)
		fprintf(stderr, "keyclick: sink keep-alive %s\n", awake ? "on" : "off");
}

/* poll() timeout until the keep-alive stream should be corked; -1 = nothing pending. */
static int awake_timeout(void)
{
	long long left;

	if (!keep_awake || awake_ms < 0)
		return -1;
	left = awake_until - now_ms();
	return left > 0 ? (int)left : 0;
}

/* Cork the keep-alive stream once nobody has typed for awake_ms. */
static void check_awake(void)
{
	if (awake_timeout() != 0)
		return;
	pa_threaded_mainloop_lock(ml);
	set_awake(0);
	pa_threaded_mainloop_unlock(ml);
}

static void play_click(void)
{
	pa_operation *op;

	pa_threaded_mainloop_lock(ml);
	if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(ctx))) {
		pa_threaded_mainloop_unlock(ml);
		die("lost connection to PulseAudio");
	}
	op = pa_context_play_sample_with_proplist(ctx, SAMPLE_NAME, NULL, PA_VOLUME_NORM,
						 click_props, NULL, NULL);
	if (op)
		pa_operation_unref(op);
	if (awake_ms >= 0) {
		if (!keep_awake && awake_ms > 0)
			set_awake(1);
		awake_until = now_ms() + awake_ms;
	}
	pa_threaded_mainloop_unlock(ml);
}

/* Mark synthetic and button devices whose key presses should not click. */
static void refresh_ignored(Display *dpy)
{
	XIDeviceInfo *info;
	int n;

	memset(ignored, 0, sizeof(ignored));
	info = XIQueryDevice(dpy, XIAllDevices, &n);
	for (int i = 0; i < n; i++) {
		int id = info[i].deviceid;

		if (id >= 0 && id < MAX_DEVICES &&
		    (strstr(info[i].name, "XTEST") || strstr(info[i].name, "gpio-keys")))
			ignored[id] = 1;
	}
	XIFreeDeviceInfo(info);
}

/* ---- evdev backend ---- */

#define MAX_KBD 16
#define NBITS(x) (((x) + 8 * sizeof(long) - 1) / (8 * sizeof(long)))
#define TEST_BIT(b, a) (((a)[(b) / (8 * sizeof(long))] >> ((b) % (8 * sizeof(long)))) & 1)

/* The kernel's struct input_event, independent of the C library's time_t size. */
struct kev {
	unsigned long sec, usec;
	uint16_t type, code;
	int32_t value;
};

static struct pollfd pfd[1 + MAX_KBD];   /* [0] = inotify on /dev/input */
static char kbd_node[1 + MAX_KBD][32];

static int is_keyboard(int fd)
{
	unsigned long ev[NBITS(EV_MAX + 1)] = { 0 }, keys[NBITS(KEY_MAX + 1)] = { 0 };
	struct input_id id;

	if (ioctl(fd, EVIOCGBIT(0, sizeof(ev)), ev) < 0 || !TEST_BIT(EV_KEY, ev))
		return 0;
	if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0)
		return 0;
	if (ioctl(fd, EVIOCGID, &id) == 0 && id.bustype == BUS_VIRTUAL)
		return 0;                    /* uinput / virtual keyboards: synthetic input */
	return TEST_BIT(KEY_A, keys) && TEST_BIT(KEY_SPACE, keys) && TEST_BIT(KEY_ENTER, keys);
}

static void scan_keyboards(int debug)
{
	DIR *d = opendir("/dev/input");
	struct dirent *de;

	if (!d)
		return;
	while ((de = readdir(d))) {
		char path[300];
		int fd, slot = 0, known = 0;

		size_t len = strlen(de->d_name);

		if (strncmp(de->d_name, "event", 5) != 0 || len >= sizeof(kbd_node[0]))
			continue;
		for (int i = 1; i <= MAX_KBD; i++) {
			if (pfd[i].fd >= 0 && !strcmp(kbd_node[i], de->d_name))
				known = 1;
			else if (pfd[i].fd < 0 && !slot)
				slot = i;
		}
		if (known || !slot)
			continue;
		snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;                    /* not ours to read (no udev uaccess) */
		if (!is_keyboard(fd)) {
			close(fd);
			continue;
		}
		pfd[slot].fd = fd;
		memcpy(kbd_node[slot], de->d_name, len + 1);
		if (debug)
			fprintf(stderr, "keyclick: listening on %s\n", path);
	}
	closedir(d);
}

static void run_evdev(void)
{
	unsigned long presses = 0;

	pfd[0].fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (pfd[0].fd < 0 || inotify_add_watch(pfd[0].fd, "/dev/input", IN_CREATE | IN_ATTRIB) < 0)
		die("cannot watch /dev/input");
	for (int i = 0; i <= MAX_KBD; i++)
		pfd[i].events = POLLIN;
	for (int i = 1; i <= MAX_KBD; i++)
		pfd[i].fd = -1;
	scan_keyboards(debug);

	for (;;) {
		int r = poll(pfd, 1 + MAX_KBD, awake_timeout());

		if (r < 0) {
			if (errno == EINTR)
				continue;
			die("poll failed");
		}
		check_awake();
		if (r == 0)
			continue;
		if (pfd[0].revents & POLLIN) {
			char buf[4096];

			while (read(pfd[0].fd, buf, sizeof(buf)) > 0)
				;
			usleep(100000);              /* let udev apply the ACL */
			scan_keyboards(debug);
		}
		for (int i = 1; i <= MAX_KBD; i++) {
			struct kev ev[64];
			ssize_t n;

			if (pfd[i].fd < 0 || !pfd[i].revents)
				continue;
			n = read(pfd[i].fd, ev, sizeof(ev));
			if (n < 0 && errno == EAGAIN)
				continue;
			if (n <= 0 || (pfd[i].revents & (POLLERR | POLLHUP | POLLNVAL))) {
				close(pfd[i].fd);    /* keyboard unplugged (cover detached) */
				pfd[i].fd = -1;
				if (debug)
					fprintf(stderr, "keyclick: %s gone\n", kbd_node[i]);
				continue;
			}
			for (size_t k = 0; k < n / sizeof(*ev); k++) {
				/* value 1 = press (2 = autorepeat, 0 = release); codes >= BTN_MISC are buttons */
				if (ev[k].type == EV_KEY && ev[k].value == 1 && ev[k].code < BTN_MISC) {
					play_click();
					if (debug)
						fprintf(stderr, "keyclick: press #%lu\n", ++presses);
				}
			}
		}
	}
}

/* ---- X11 backend ---- */

static void run_x11(void)
{
	unsigned char raw_mask[XIMaskLen(XI_LASTEVENT)] = { 0 };
	unsigned char hier_mask[XIMaskLen(XI_LASTEVENT)] = { 0 };
	XIEventMask masks[2];
	int xi_opcode, ev, err, major = 2, minor = 0;
	unsigned long presses = 0;
	Display *dpy;

	dpy = XOpenDisplay(NULL);
	if (!dpy)
		die("cannot open X display");
	if (!XQueryExtension(dpy, "XInputExtension", &xi_opcode, &ev, &err))
		die("X server has no XInput extension");
	if (XIQueryVersion(dpy, &major, &minor) != Success || major < 2)
		die("XInput 2.0 not available");

	/* Raw key presses once per press (via the master device); device hotplug notifications. */
	XISetMask(raw_mask, XI_RawKeyPress);
	masks[0] = (XIEventMask){ XIAllMasterDevices, sizeof(raw_mask), raw_mask };
	XISetMask(hier_mask, XI_HierarchyChanged);
	masks[1] = (XIEventMask){ XIAllDevices, sizeof(hier_mask), hier_mask };
	XISelectEvents(dpy, DefaultRootWindow(dpy), masks, 2);
	refresh_ignored(dpy);
	XFlush(dpy);

	for (;;) {
		XEvent e;
		XGenericEventCookie *c = &e.xcookie;

		/* Block in poll() rather than XNextEvent() so the keep-alive can time out. */
		if (!XPending(dpy)) {
			struct pollfd xp = { .fd = ConnectionNumber(dpy), .events = POLLIN };

			if (poll(&xp, 1, awake_timeout()) < 0 && errno != EINTR)
				die("poll failed");
			check_awake();
			if (!XPending(dpy))
				continue;
		}
		XNextEvent(dpy, &e);
		if (c->type != GenericEvent || c->extension != xi_opcode || !XGetEventData(dpy, c))
			continue;
		if (c->evtype == XI_RawKeyPress) {
			const XIRawEvent *r = c->data;

			if (!(r->flags & XIKeyRepeat) &&
			    !(r->sourceid >= 0 && r->sourceid < MAX_DEVICES && ignored[r->sourceid])) {
				play_click();
				if (debug)
					fprintf(stderr, "keyclick: press #%lu\n", ++presses);
			}
		} else if (c->evtype == XI_HierarchyChanged) {
			refresh_ignored(dpy);
		}
		XFreeEventData(dpy, c);
	}
}

int main(void)
{
	const char *backend = getenv("KEYCLICK_BACKEND");
	const char *awake = getenv("KEYCLICK_AWAKE");
	int use_evdev;
	size_t frames;
	int16_t *pcm;

	debug = getenv("KEYCLICK_DEBUG") && *getenv("KEYCLICK_DEBUG");
	if (awake && *awake)
		awake_ms = (long)(atof(awake) * 1000);
	if (backend && *backend)
		use_evdev = !strcmp(backend, "evdev");
	else
		use_evdev = getenv("WAYLAND_DISPLAY") && *getenv("WAYLAND_DISPLAY");

	pcm = make_click(&frames, env_double("KEYCLICK_VOLUME", 0.4), env_double("KEYCLICK_FREQ", 750));
	pulse_setup(pcm, frames);
	free(pcm);

	if (use_evdev)
		run_evdev();
	else
		run_x11();
	return 0;
}
