/*
 * ALSA SEQ < - > JACK MIDI bridge
 *
 * Copyright (c) 2006,2007 Dmitry S. Baikov <c0ff@konstruktiv.org>
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307 USA
 */

/*
 * alsa_seqmidi_read:
 *	add new ports
 * 	reads queued snd_seq_event's
 * 	if PORT_EXIT: mark port as dead
 * 	if PORT_ADD, PORT_CHANGE: send addr to port_thread (it also may mark port as dead)
 * 	else process input event
 * 	remove dead ports and send them to port_thread
 *
 * alsa_seqmidi_write:
 * 	remove dead ports and send them to port_thread
 * 	add new ports
 * 	queue output events
 *
 * port_thread:
 * 	wait for port_sem
 * 	free deleted ports
 * 	create new ports or mark existing as dead
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE	/* sem_clockwait() */
#endif

#include <alsa/asoundlib.h>

#include <stdlib.h>
#include <stdio.h>
#include <signal.h>
#include <semaphore.h>
#include <pthread.h>
#include <time.h>
#include <ctype.h>

#include "midiport.h"
#include "ringbuffer.h"
#include "alsa_midi_impl.h"
#include "JackError.h"

#define NSEC_PER_SEC ((int64_t)1000*1000*1000)
#define NSEC_PER_USEC ((int64_t)1000)

enum {
	MAX_PORTS = 64,
	/* Capacity of the port hand-over rings (new_ports, port_add, port_del).
	 * Was MAX_PORTS (~63 usable): more exportable ALSA sequencer ports than
	 * that at startup, or a burst of announcements in one period, tripped
	 * an assert() and aborted the server. */
	PORT_RING_ENTRIES = 1024,
	MAX_EVENT_SIZE = 1024,
	OUT_RING_SIZE = 256*1024,	/* process callback -> output thread */
	OUT_PENDING = 4096,		/* events waiting in the output thread */
	OUT_INLINE = 8,			/* larger ones (SysEx) are allocated */
};

typedef struct port_t port_t;

enum {
	PORT_HASH_BITS = 4,
	PORT_HASH_SIZE = 1 << PORT_HASH_BITS
};

typedef port_t* port_hash_t[PORT_HASH_SIZE];

struct port_t {
	port_t *next;
	int is_dead;
	char name[64];
	snd_seq_addr_t remote;
	jack_port_t *jack_port;

	jack_ringbuffer_t *early_events; // alsa_midi_event_t + data
	jack_time_t last_out_time;

	void *jack_buf;
};

typedef struct {
	snd_midi_event_t *codec;

	jack_ringbuffer_t *new_ports;

	port_t *ports[MAX_PORTS];
} stream_t;

/* process callback -> output thread: this, then the bytes */
typedef struct {
	jack_time_t due;	/* JACK's clock, usecs */
	snd_seq_addr_t dest;
	uint32_t size;
} out_head_t;

typedef struct {
	jack_time_t due;
	uint32_t order;		/* events due at once leave as they came */
	uint32_t size;
	snd_seq_addr_t dest;
	union {
		unsigned char bytes[OUT_INLINE];
		unsigned char *ptr;
	} u;
} out_event_t;

typedef struct alsa_seqmidi {
	alsa_midi_t ops;
	jack_client_t *jack;

	snd_seq_t *seq;
	snd_seq_queue_timer_t* timer;
	int client_id;
	int port_id;
	int queue;	/* stamps the input */
	int queue_tickless;	/* its timer is off: queue time = CLOCK_MONOTONIC - queue_epoch */
	int64_t queue_epoch;

	pthread_t out_thread;
	int out_walking;
	sem_t out_sem;
	jack_ringbuffer_t *out_ring;	/* out_head_t + data */
	out_event_t *out_heap;	/* output thread: the next one due first */
	int out_pending;
	uint32_t out_order;
	int out_dropped;

	int keep_walking;

	pthread_t port_thread;
	sem_t port_sem;
	jack_ringbuffer_t *port_add; // snd_seq_addr_t
	jack_ringbuffer_t *port_del; // port_t*

	stream_t stream[2];

	char alsa_name[32];
	int midi_in_cnt;
	int midi_out_cnt;
} alsa_seqmidi_t;

struct alsa_midi_event {
	int64_t time;
	int size;
};
typedef struct alsa_midi_event alsa_midi_event_t;

struct process_info {
	int dir;
	jack_nframes_t nframes;
	jack_nframes_t period_start;
	jack_nframes_t sample_rate;
	jack_nframes_t cur_frames;
	int wrote;	/* output for the output thread */
	int64_t alsa_time;
	jack_time_t jack_time;
	int have_alsa_time;	/* alsa_time and jack_time sampled together (need_alsa_time) */
};

enum PortType { PORT_INPUT = 0, PORT_OUTPUT = 1 };

typedef void (*port_jack_func)(alsa_seqmidi_t *self, port_t *port,struct process_info* info);
static void do_jack_input(alsa_seqmidi_t *self, port_t *port, struct process_info* info);
static void do_jack_output(alsa_seqmidi_t *self, port_t *port, struct process_info* info);

typedef struct {
	int alsa_mask;
	int jack_caps;
	char name[9];
	port_jack_func jack_func;
} port_type_t;

static port_type_t port_type[2] = {
	{
		SND_SEQ_PORT_CAP_SUBS_READ,
		JackPortIsOutput,
		"capture",
		do_jack_input
	},
	{
		SND_SEQ_PORT_CAP_SUBS_WRITE,
		JackPortIsInput,
		"playback",
		do_jack_output
	}
};

static void alsa_seqmidi_delete(alsa_midi_t *m);
static int alsa_seqmidi_attach(alsa_midi_t *m);
static int alsa_seqmidi_detach(alsa_midi_t *m);
static int alsa_seqmidi_start(alsa_midi_t *m);
static int alsa_seqmidi_stop(alsa_midi_t *m);
static void alsa_seqmidi_read(alsa_midi_t *m, jack_nframes_t nframes);
static void alsa_seqmidi_write(alsa_midi_t *m, jack_nframes_t nframes);

static
void stream_init(alsa_seqmidi_t *self, int dir)
{
	stream_t *str = &self->stream[dir];

	str->new_ports = jack_ringbuffer_create(PORT_RING_ENTRIES*sizeof(port_t*));
	snd_midi_event_new(MAX_EVENT_SIZE, &str->codec);
}

static void port_free(alsa_seqmidi_t *self, port_t *port);
static void free_ports(alsa_seqmidi_t *self, jack_ringbuffer_t *ports);

static
void stream_attach(alsa_seqmidi_t *self, int dir)
{
}

static
void stream_detach(alsa_seqmidi_t *self, int dir)
{
	stream_t *str = &self->stream[dir];
	int i;

	free_ports(self, str->new_ports);

	// delete all ports from hash
	for (i=0; i<PORT_HASH_SIZE; ++i) {
		port_t *port = str->ports[i];
		while (port) {
			port_t *next = port->next;
			port_free(self, port);
			port = next;
		}
		str->ports[i] = NULL;
	}
}

static
void stream_close(alsa_seqmidi_t *self, int dir)
{
	stream_t *str = &self->stream[dir];

	if (str->codec)
		snd_midi_event_free(str->codec);
	if (str->new_ports)
		jack_ringbuffer_free(str->new_ports);
}

alsa_midi_t* alsa_seqmidi_new(jack_client_t *client, const char* alsa_name)
{
	alsa_seqmidi_t *self = calloc(1, sizeof(alsa_seqmidi_t));
	debug_log("midi: new");
	if (!self)
		return NULL;
	self->jack = client;
	if (!alsa_name)
		alsa_name = "jack_midi";
	snprintf(self->alsa_name, sizeof(self->alsa_name), "%s", alsa_name);

	self->port_add = jack_ringbuffer_create(PORT_RING_ENTRIES*sizeof(snd_seq_addr_t));
	self->port_del = jack_ringbuffer_create(PORT_RING_ENTRIES*sizeof(port_t*));
	sem_init(&self->port_sem, 0, 0);
	sem_init(&self->out_sem, 0, 0);
	self->out_ring = jack_ringbuffer_create(OUT_RING_SIZE);
	self->out_heap = calloc(OUT_PENDING, sizeof(out_event_t));

	stream_init(self, PORT_INPUT);
	stream_init(self, PORT_OUTPUT);

	self->midi_in_cnt = 0;
	self->midi_out_cnt = 0;
	self->ops.destroy = alsa_seqmidi_delete;
	self->ops.attach = alsa_seqmidi_attach;
	self->ops.detach = alsa_seqmidi_detach;
	self->ops.start = alsa_seqmidi_start;
	self->ops.stop = alsa_seqmidi_stop;
	self->ops.read = alsa_seqmidi_read;
	self->ops.write = alsa_seqmidi_write;
	return &self->ops;
}

static
void alsa_seqmidi_delete(alsa_midi_t *m)
{
	alsa_seqmidi_t *self = (alsa_seqmidi_t*) m;

	debug_log("midi: delete");
	alsa_seqmidi_detach(m);

	stream_close(self, PORT_OUTPUT);
	stream_close(self, PORT_INPUT);

	jack_ringbuffer_free(self->port_add);
	jack_ringbuffer_free(self->port_del);
	jack_ringbuffer_free(self->out_ring);
	free(self->out_heap);
	sem_close(&self->port_sem);
	sem_destroy(&self->out_sem);

	free(self);
}

/*
 * ==================== The queue ==============================
 *
 * The queue only stamps input (update_timestamp_of_queue() in the kernel). For
 * that it has to run, but not to tick: the kernel adds the time since the last
 * tick to the queue's time. A ticking timer costs an interrupt per tick, MIDI or
 * not, and the stamps are late by as much as the last tick was. So the queue is
 * started and its timer opened anew: the new one isn't started, the queue goes
 * on running and its time is CLOCK_MONOTONIC less a constant. Checked here, as
 * nothing promises it; if it doesn't hold the timer ticks, at its default rate.
 */
static
int64_t monotonic_nsec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec;
}

/* CLOCK_MONOTONIC at the queue's time 0, the best of some samples; returns
 * whether the queue runs */
static
int queue_sample_epoch(alsa_seqmidi_t *self, int64_t *epoch)
{
	snd_seq_queue_status_t *status;
	int64_t best = INT64_MAX;
	int i, running = 1;

	snd_seq_queue_status_alloca(&status);
	for (i = 0; i < 32; ++i) {
		const snd_seq_real_time_t *t;
		int64_t before = monotonic_nsec(), after;
		if (snd_seq_get_queue_status(self->seq, self->queue, status) < 0)
			return 0;
		after = monotonic_nsec();
		running = running && snd_seq_queue_status_get_status(status);
		t = snd_seq_queue_status_get_real_time(status);
		if (after - before < best) {
			best = after - before;
			*epoch = before + best / 2 - (t->tv_sec * NSEC_PER_SEC + t->tv_nsec);
		}
	}
	return running;
}

static
void queue_start(alsa_seqmidi_t *self)
{
	int64_t epoch = 0, later = 0;
	int err;

	self->queue_tickless = 0;

	snd_seq_start_queue(self->seq, self->queue, 0);
	snd_seq_drain_output(self->seq);

	if ((err = snd_seq_get_queue_timer(self->seq, self->queue, self->timer)) == 0)
		err = snd_seq_set_queue_timer(self->seq, self->queue, self->timer);
	if (err < 0) {
		error_log("failed to set the alsa queue timer: %s", snd_strerror(err));
	} else if (queue_sample_epoch(self, &epoch)) {
		usleep(3000);
		if (queue_sample_epoch(self, &later) &&
		    llabs(later - epoch) < 100 * NSEC_PER_USEC) {
			self->queue_epoch = later;
			self->queue_tickless = 1;
			return;
		}
	}

	info_log("alsa queue: with a ticking timer");
	snd_seq_start_queue(self->seq, self->queue, 0);
	snd_seq_drain_output(self->seq);
}

/*
 * ==================== The output thread ==============================
 *
 * The process callback says what is due when; this thread sends it, at that
 * time. Nothing pending: it sleeps until the process callback wakes it.
 */
static
int out_before(const out_event_t *a, const out_event_t *b)
{
	if (a->due != b->due)
		return a->due < b->due;
	return (int32_t)(a->order - b->order) < 0;
}

static
void out_push(alsa_seqmidi_t *self, const out_event_t *ev)
{
	out_event_t *h = self->out_heap;
	int i = self->out_pending++;

	while (i > 0 && out_before(ev, &h[(i - 1) / 2])) {
		h[i] = h[(i - 1) / 2];
		i = (i - 1) / 2;
	}
	h[i] = *ev;
}

static
void out_pop(alsa_seqmidi_t *self, out_event_t *ev)
{
	out_event_t *h = self->out_heap;
	int n = --self->out_pending, i = 0;
	out_event_t last = h[n];

	*ev = h[0];
	for (;;) {
		int c = 2 * i + 1;
		if (c >= n)
			break;
		if (c + 1 < n && out_before(&h[c + 1], &h[c]))
			++c;
		if (!out_before(&h[c], &last))
			break;
		h[i] = h[c];
		i = c;
	}
	h[i] = last;
}

/* Takes over what the process callback has written */
static
void out_fetch(alsa_seqmidi_t *self)
{
	jack_ringbuffer_t *ring = self->out_ring;
	out_head_t head;

	while (self->out_pending < OUT_PENDING &&
	       jack_ringbuffer_peek(ring, (char*)&head, sizeof(head)) == sizeof(head) &&
	       jack_ringbuffer_read_space(ring) >= sizeof(head) + head.size) {
		out_event_t ev;
		unsigned char *data = ev.u.bytes;

		jack_ringbuffer_read_advance(ring, sizeof(head));
		if (head.size > OUT_INLINE && !(data = ev.u.ptr = malloc(head.size))) {
			jack_ringbuffer_read_advance(ring, head.size);
			continue;
		}
		jack_ringbuffer_read(ring, (char*)data, head.size);
		ev.due = head.due;
		ev.order = self->out_order++;
		ev.size = head.size;
		ev.dest = head.dest;
		out_push(self, &ev);
	}
}

static
void out_send(alsa_seqmidi_t *self, out_event_t *ev)
{
	snd_midi_event_t *codec = self->stream[PORT_OUTPUT].codec;
	const unsigned char *data = ev->size > OUT_INLINE ? ev->u.ptr : ev->u.bytes;
	long done = 0;

	snd_midi_event_reset_encode(codec);
	while (done < (long)ev->size) {
		snd_seq_event_t alsa_event;
		long used;

		snd_seq_ev_clear(&alsa_event);
		used = snd_midi_event_encode(codec, data + done, ev->size - done, &alsa_event);
		if (used <= 0)
			break; // invalid event
		done += used;
		if (alsa_event.type == SND_SEQ_EVENT_NONE)
			continue;
		snd_seq_ev_set_source(&alsa_event, self->port_id);
		snd_seq_ev_set_dest(&alsa_event, ev->dest.client, ev->dest.port);
		snd_seq_ev_set_direct(&alsa_event);
		snd_seq_event_output_direct(self->seq, &alsa_event);
	}
	if (ev->size > OUT_INLINE)
		free(ev->u.ptr);
}

/*
 * Sleeps until something new comes or it may be time. A CPU in deep idle takes
 * up to about a millisecond to wake, and it goes the deeper the longer the sleep:
 * so the last stretches to the due time are short sleeps.
 */
static
void out_sleep(alsa_seqmidi_t *self, int64_t usecs)
{
	static const int leads[] = { 2000, 600, 150 };
	struct timespec ts;
	int64_t until;
	unsigned int i;

	for (i = 0; i < sizeof(leads) / sizeof(leads[0]); ++i)
		if (usecs > leads[i]) {
			usecs -= leads[i];
			break;
		}
	until = monotonic_nsec() + usecs * NSEC_PER_USEC;
	ts.tv_sec = until / NSEC_PER_SEC;
	ts.tv_nsec = until % NSEC_PER_SEC;
	sem_clockwait(&self->out_sem, CLOCK_MONOTONIC, &ts);
}

static
void* out_thread(void *arg)
{
	alsa_seqmidi_t *self = arg;
	int dropped = __atomic_load_n(&self->out_dropped, __ATOMIC_RELAXED);

	for (;;) {
		int walking = __atomic_load_n(&self->out_walking, __ATOMIC_ACQUIRE);
		int n = __atomic_load_n(&self->out_dropped, __ATOMIC_RELAXED);

		if (n != dropped) {
			error_log("alsa_seqmidi: output full, %d events lost", n - dropped);
			dropped = n;
		}
		out_fetch(self);
		if (self->out_pending) {
			out_event_t ev;
			int64_t wait = (int64_t)(self->out_heap[0].due - jack_get_time());

			// when stopped, all that is due within the next periods still leaves in time
			if (wait > 0 && (walking || wait < 1000000)) {
				out_sleep(self, wait);
				continue;
			}
			out_pop(self, &ev);
			out_send(self, &ev);
			continue;
		}
		if (!walking)
			return NULL;
		sem_wait(&self->out_sem);
	}
}

static
int out_thread_start(alsa_seqmidi_t *self)
{
	int prio = jack_server_priority(self->jack) - 1;

	jack_ringbuffer_reset(self->out_ring);
	__atomic_store_n(&self->out_walking, 1, __ATOMIC_RELEASE);
	if (jack_is_realtime(self->jack) && prio > 0 &&
	    !jack_client_create_thread(self->jack, &self->out_thread, prio, 1, out_thread, self))
		return 0;
	if (!jack_client_create_thread(self->jack, &self->out_thread, 0, 0, out_thread, self))
		return 0;
	__atomic_store_n(&self->out_walking, 0, __ATOMIC_RELEASE);
	error_log("alsa_seqmidi: cannot create the output thread");
	return -1;
}

static
void out_thread_stop(alsa_seqmidi_t *self)
{
	if (!__atomic_exchange_n(&self->out_walking, 0, __ATOMIC_ACQ_REL))
		return;
	sem_post(&self->out_sem);
	pthread_join(self->out_thread, NULL);
}

static
int alsa_seqmidi_attach(alsa_midi_t *m)
{
	alsa_seqmidi_t *self = (alsa_seqmidi_t*) m;
	int err;

	debug_log("midi: attach");

	if (self->seq)
		return -EALREADY;

	if ((err = snd_seq_open(&self->seq, "hw", SND_SEQ_OPEN_DUPLEX, 0)) < 0) {
		error_log("failed to open alsa seq");
		return err;
	}
	if ((err = snd_seq_queue_timer_malloc(&self->timer)) < 0) {
		error_log("failed to allocate timer");
		return err;
	}
	snd_seq_set_client_name(self->seq, self->alsa_name);
	self->port_id = snd_seq_create_simple_port(self->seq, "port",
		SND_SEQ_PORT_CAP_READ|SND_SEQ_PORT_CAP_WRITE
#ifndef JACK_MIDI_DEBUG
		|SND_SEQ_PORT_CAP_NO_EXPORT
#endif
		,SND_SEQ_PORT_TYPE_APPLICATION);
	self->client_id = snd_seq_client_id(self->seq);

	self->queue = snd_seq_alloc_queue(self->seq);

	queue_start(self);

	stream_attach(self, PORT_INPUT);
	stream_attach(self, PORT_OUTPUT);

	snd_seq_nonblock(self->seq, 1);

	return 0;
}

static
int alsa_seqmidi_detach(alsa_midi_t *m)
{
	alsa_seqmidi_t *self = (alsa_seqmidi_t*) m;

	debug_log("midi: detach");

	if (!self->seq)
		return -EALREADY;

	alsa_seqmidi_stop(m);

	jack_ringbuffer_reset(self->port_add);
	free_ports(self, self->port_del);

	stream_detach(self, PORT_INPUT);
	stream_detach(self, PORT_OUTPUT);

	snd_seq_queue_timer_free(self->timer);

	snd_seq_close(self->seq);
	self->seq = NULL;

	return 0;
}

static void* port_thread(void *);

static void add_existing_ports(alsa_seqmidi_t *self);
static void update_ports(alsa_seqmidi_t *self);
static void add_ports(stream_t *str);

static
int alsa_seqmidi_start(alsa_midi_t *m)
{
	alsa_seqmidi_t *self = (alsa_seqmidi_t*) m;
	int err;

	debug_log("midi: start");

	if (!self->seq)
		return -EBADF;

	if (self->keep_walking)
		return -EALREADY;

	snd_seq_connect_from(self->seq, self->port_id, SND_SEQ_CLIENT_SYSTEM, SND_SEQ_PORT_SYSTEM_ANNOUNCE);
	snd_seq_drop_input(self->seq);

	add_existing_ports(self);
	update_ports(self);
	add_ports(&self->stream[PORT_INPUT]);
	add_ports(&self->stream[PORT_OUTPUT]);

	if (out_thread_start(self))
		return -EAGAIN;

	self->keep_walking = 1;

	if ((err = pthread_create(&self->port_thread, NULL, port_thread, self))) {
		self->keep_walking = 0;
		out_thread_stop(self);
		return -errno;
	}

	return 0;
}

static
int alsa_seqmidi_stop(alsa_midi_t *m)
{
	alsa_seqmidi_t *self = (alsa_seqmidi_t*) m;

	debug_log("midi: stop");

	if (!self->keep_walking)
		return -EALREADY;

	snd_seq_disconnect_from(self->seq, self->port_id, SND_SEQ_CLIENT_SYSTEM, SND_SEQ_PORT_SYSTEM_ANNOUNCE);

	self->keep_walking = 0;

	sem_post(&self->port_sem);
	pthread_join(self->port_thread, NULL);
	self->port_thread = 0;
	out_thread_stop(self);

	return 0;
}

static
int alsa_connect_from(alsa_seqmidi_t *self, int client, int port)
{
	snd_seq_port_subscribe_t* sub;
	snd_seq_addr_t seq_addr;
	int err;

	snd_seq_port_subscribe_alloca(&sub);
	seq_addr.client = client;
	seq_addr.port = port;
	snd_seq_port_subscribe_set_sender(sub, &seq_addr);
	seq_addr.client = self->client_id;
	seq_addr.port = self->port_id;
	snd_seq_port_subscribe_set_dest(sub, &seq_addr);

	snd_seq_port_subscribe_set_time_update(sub, 1);
	snd_seq_port_subscribe_set_queue(sub, self->queue);
	snd_seq_port_subscribe_set_time_real(sub, 1);

	if ((err=snd_seq_subscribe_port(self->seq, sub)))
		error_log("can't subscribe to %d:%d - %s", client, port, snd_strerror(err));
	return err;
}

/*
 * ==================== Port routines =============================
 */
static inline
int port_hash(snd_seq_addr_t addr)
{
	return (addr.client + addr.port) % PORT_HASH_SIZE;
}

static
port_t* port_get(port_hash_t hash, snd_seq_addr_t addr)
{
	port_t **pport = &hash[port_hash(addr)];
	while (*pport) {
		port_t *port = *pport;
		if (port->remote.client == addr.client && port->remote.port == addr.port)
			return port;
		pport = &port->next;
	}
	return NULL;
}

static
void port_insert(port_hash_t hash, port_t *port)
{
	port_t **pport = &hash[port_hash(port->remote)];
	port->next = *pport;
	*pport = port;
}

static
void port_setdead(port_hash_t hash, snd_seq_addr_t addr)
{
	port_t *port = port_get(hash, addr);
	if (port)
		port->is_dead = 1; // see jack_process
	else {
		debug_log("port_setdead: not found (%d:%d)", addr.client, addr.port);
	}
}

static
void port_free(alsa_seqmidi_t *self, port_t *port)
{
	//snd_seq_disconnect_from(self->seq, self->port_id, port->remote.client, port->remote.port);
	//snd_seq_disconnect_to(self->seq, self->port_id, port->remote.client, port->remote.port);
	if (port->early_events)
		jack_ringbuffer_free(port->early_events);
	if (port->jack_port)
		jack_port_unregister(self->jack, port->jack_port);
	info_log("port deleted: %s", port->name);

	free(port);
}

static
port_t* port_create(alsa_seqmidi_t *self, int type, snd_seq_addr_t addr, const snd_seq_port_info_t *info)
{
	snd_seq_client_info_t* client_info;
	port_t *port;
	char *c;
	int err;
	int jack_caps;
        char name[128];

	port = calloc(1, sizeof(port_t));
	if (!port)
		return NULL;

	port->remote = addr;

	snd_seq_client_info_alloca (&client_info);
	snd_seq_get_any_client_info (self->seq, addr.client, client_info);

	jack_caps = port_type[type].jack_caps;

	/* mark anything that looks like a hardware port as physical&terminal */

	if (snd_seq_port_info_get_type (info) & (SND_SEQ_PORT_TYPE_HARDWARE|SND_SEQ_PORT_TYPE_PORT|SND_SEQ_PORT_TYPE_SPECIFIC)) {
		jack_caps |= (JackPortIsPhysical | JackPortIsTerminal);
	}

	if (jack_caps & JackPortIsOutput)
		snprintf(name, sizeof(name), "system:midi_capture_%d", ++self->midi_in_cnt);
	else
		snprintf(name, sizeof(name), "system:midi_playback_%d", ++self->midi_out_cnt);

	port->jack_port = jack_port_register(self->jack,
		name, JACK_DEFAULT_MIDI_TYPE, jack_caps, 0);
	if (!port->jack_port)
		goto failed;

	// First alias: Jack1-compatible port name. -ag
	const char *prefix = "alsa_midi:";
	const char *device_name = snd_seq_client_info_get_name(client_info);
	const char* port_name = snd_seq_port_info_get_name (info);
	const char* type_name = jack_caps & JackPortIsOutput ? "out" : "in";
	// This code is pilfered from Jack1. -ag
	if (strstr (port_name, device_name) == port_name) {
	  /* entire client name is part of the port name so don't replicate it */
	  snprintf (port->name,
		    sizeof(port->name),
		    "%s%s (%s)",
		    prefix,
		    port_name,
		    type_name);
	} else {
	  snprintf (port->name,
		    sizeof(port->name),
		    "%s%s %s (%s)",
		    prefix,
		    device_name,
		    port_name,
		    type_name);
	}

	// replace all offending characters with ' '
	for (c = port->name; *c; ++c) {
		if (!isalnum(*c) && *c != ' ' && *c != '/' && *c != '_' && *c != ':' && *c != '(' && *c != ')') {
			*c = ' ';
		}
	}

	jack_port_set_alias (port->jack_port, port->name);
	// Pretty-name metadata is the same as first alias without the prefix.
	jack_port_set_default_metadata (port->jack_port, port->name+strlen(prefix));

	// Second alias: Strip the alsa_midi prefix, so that devices appear
	// under their ALSA names. Use the ALSA port names (without device
	// prefix) for the individual ports. -ag
	if (strstr (port_name, device_name) == port_name) {
	  // remove the device name prefix from the port name if present
	  port_name += strlen(device_name);
	  while (*port_name == ' ' || *port_name == '\t')
	    port_name++;
	}
	snprintf(port->name, sizeof(port->name), "%s:%s (%s)",
		 device_name, port_name, port_type[type].name);

	// replace all offending characters with ' '
	for (c = port->name; *c; ++c) {
		if (!isalnum(*c) && *c != ' ' && *c != '/' && *c != '_' && *c != ':' && *c != '(' && *c != ')') {
			*c = ' ';
		}
	}

	jack_port_set_alias (port->jack_port, port->name);

	if (type == PORT_INPUT)
		err = alsa_connect_from(self, port->remote.client, port->remote.port);
	else
		err = snd_seq_connect_to(self->seq, self->port_id, port->remote.client, port->remote.port);
	if (err)
		goto failed;

	port->early_events = jack_ringbuffer_create(MAX_EVENT_SIZE*16);

	info_log("port created: %s", port->name);
	return port;

 failed:
 	port_free(self, port);
	return NULL;
}

/*
 * ==================== Port add/del handling thread ==============================
 */
static
void update_port_type(alsa_seqmidi_t *self, int type, snd_seq_addr_t addr, int caps, const snd_seq_port_info_t *info)
{
	stream_t *str = &self->stream[type];
	int alsa_mask = port_type[type].alsa_mask;
	port_t *port = port_get(str->ports, addr);

	debug_log("update_port_type(%d:%d)", addr.client, addr.port);

	if (port && (caps & alsa_mask)!=alsa_mask) {
		debug_log("setdead: %s", port->name);
		port->is_dead = 1;
	}

	if (!port && (caps & alsa_mask)==alsa_mask) {
		port = port_create(self, type, addr, info);
		if (!port)
			return;
		if (jack_ringbuffer_write_space(str->new_ports) < sizeof(port)) {
			if (!self->keep_walking) {
				/* startup: the process callback is not running yet */
				add_ports(str);
			} else {
				/* port thread: give the process callback time to take them */
				int i;
				for (i = 0; i < 100 && jack_ringbuffer_write_space(str->new_ports) < sizeof(port); ++i)
					usleep(10000);
			}
		}
		if (jack_ringbuffer_write_space(str->new_ports) >= sizeof(port)) {
			jack_ringbuffer_write(str->new_ports, (char*)&port, sizeof(port));
		} else {
			error_log("alsa_seqmidi: too many new ports, dropping %s", port->name);
			port_free(self, port);
		}
	}
}

static
void update_port(alsa_seqmidi_t *self, snd_seq_addr_t addr, const snd_seq_port_info_t *info)
{
	unsigned int port_caps = snd_seq_port_info_get_capability(info);
	if (port_caps & SND_SEQ_PORT_CAP_NO_EXPORT)
		return;
	update_port_type(self, PORT_INPUT, addr, port_caps, info);
	update_port_type(self, PORT_OUTPUT,addr, port_caps, info);
}

static
void free_ports(alsa_seqmidi_t *self, jack_ringbuffer_t *ports)
{
	port_t *port;
	int sz;
	while ((sz = jack_ringbuffer_read(ports, (char*)&port, sizeof(port)))) {
		assert (sz == sizeof(port));
		port_free(self, port);
	}
}

static
void update_ports(alsa_seqmidi_t *self)
{
	snd_seq_addr_t addr;
	snd_seq_port_info_t *info;
	int size;

	snd_seq_port_info_alloca(&info);

	while ((size = jack_ringbuffer_read(self->port_add, (char*)&addr, sizeof(addr)))) {

		int err;

		assert (size == sizeof(addr));
		assert (addr.client != self->client_id);
		if ((err=snd_seq_get_any_port_info(self->seq, addr.client, addr.port, info))>=0) {
			update_port(self, addr, info);
		} else {
			//port_setdead(self->stream[PORT_INPUT].ports, addr);
			//port_setdead(self->stream[PORT_OUTPUT].ports, addr);
		}
	}
}

static
void* port_thread(void *arg)
{
	alsa_seqmidi_t *self = arg;

	while (self->keep_walking) {
		sem_wait(&self->port_sem);
		free_ports(self, self->port_del);
		update_ports(self);
	}
	debug_log("port_thread exited");
	return NULL;
}

static
void add_existing_ports(alsa_seqmidi_t *self)
{
	snd_seq_addr_t addr;
	snd_seq_client_info_t *client_info;
	snd_seq_port_info_t *port_info;

	snd_seq_client_info_alloca(&client_info);
	snd_seq_port_info_alloca(&port_info);
	snd_seq_client_info_set_client(client_info, -1);
	while (snd_seq_query_next_client(self->seq, client_info) >= 0)
	{
		addr.client = snd_seq_client_info_get_client(client_info);
		if (addr.client == SND_SEQ_CLIENT_SYSTEM || addr.client == self->client_id)
			continue;
		snd_seq_port_info_set_client(port_info, addr.client);
		snd_seq_port_info_set_port(port_info, -1);
		while (snd_seq_query_next_port(self->seq, port_info) >= 0)
		{
			addr.port = snd_seq_port_info_get_port(port_info);
			update_port(self, addr, port_info);
		}
	}
}

/*
 * =================== Input/output port handling =========================
 */
static
void set_process_info(struct process_info *info, alsa_seqmidi_t *self, int dir, jack_nframes_t nframes)
{
	info->dir = dir;

	info->period_start = jack_last_frame_time(self->jack);
	info->nframes = nframes;
	info->sample_rate = jack_get_sample_rate(self->jack);

	info->cur_frames = jack_frame_time(self->jack);
	info->have_alsa_time = 0;
	info->wrote = 0;

	if (info->period_start + info->nframes < info->cur_frames) {
		int periods_lost = (info->cur_frames - info->period_start) / info->nframes;
		info->period_start += periods_lost * info->nframes;
		debug_log("xrun detected: %d periods lost\n", periods_lost);
	}
}

/*
 * ALSA's queue real time and JACK's clock, sampled together; input events are
 * placed by the difference of the two. Only needed when there is an event to
 * place. The time of a tickless queue needs no ioctl (which takes the queue
 * lock, an rt_mutex on PREEMPT_RT).
 */
static
void need_alsa_time(alsa_seqmidi_t *self, struct process_info *info)
{
	const snd_seq_real_time_t* alsa_time;
	snd_seq_queue_status_t *status;

	if (info->have_alsa_time)
		return;
	info->have_alsa_time = 1;
	info->jack_time = jack_get_time();
	if (self->queue_tickless) {
		info->alsa_time = monotonic_nsec() - self->queue_epoch;
		return;
	}
	// immediately get alsa'a real time (uhh, why everybody has their own 'real' time)
	snd_seq_queue_status_alloca(&status);
	snd_seq_get_queue_status(self->seq, self->queue, status);
	alsa_time = snd_seq_queue_status_get_real_time(status);
	info->alsa_time = alsa_time->tv_sec * NSEC_PER_SEC + alsa_time->tv_nsec;
}

static
void add_ports(stream_t *str)
{
	port_t *port;
	while (jack_ringbuffer_read(str->new_ports, (char*)&port, sizeof(port))) {
		debug_log("jack: inserted port %s\n", port->name);
		port_insert(str->ports, port);
	}
}

static
void jack_process(alsa_seqmidi_t *self, struct process_info *info)
{
	stream_t *str = &self->stream[info->dir];
	port_jack_func process = port_type[info->dir].jack_func;
	int i, del=0;

	add_ports(str);

	// process ports
	for (i=0; i<PORT_HASH_SIZE; ++i) {
		port_t **pport = &str->ports[i];
		while (*pport) {
			port_t *port = *pport;
			port->jack_buf = jack_port_get_buffer(port->jack_port, info->nframes);
			if (info->dir == PORT_INPUT)
				jack_midi_clear_buffer(port->jack_buf);

			if (!port->is_dead)
				(*process)(self, port, info);
			else if (jack_ringbuffer_write_space(self->port_del) >= sizeof(port)) {
				debug_log("jack: removed port %s", port->name);
				*pport = port->next;
				jack_ringbuffer_write(self->port_del, (char*)&port, sizeof(port));
				del++;
				continue;
			}

			pport = &port->next;
		}
	}

	if (del)
		sem_post(&self->port_sem);
}

/*
 * ============================ Input ==============================
 */
static
void do_jack_input(alsa_seqmidi_t *self, port_t *port, struct process_info *info)
{
	// process port->early_events
	alsa_midi_event_t ev;
	while (jack_ringbuffer_read(port->early_events, (char*)&ev, sizeof(ev))) {
		jack_midi_data_t* buf;
		int64_t time = ev.time - info->period_start;
		if (time < 0)
			time = 0;
		else if (time >= info->nframes)
			time = info->nframes - 1;
		buf = jack_midi_event_reserve(port->jack_buf, (jack_nframes_t)time, ev.size);
		if (buf)
			jack_ringbuffer_read(port->early_events, (char*)buf, ev.size);
		else
			jack_ringbuffer_read_advance(port->early_events, ev.size);
		debug_log("input: it's time for %d bytes at %lld", ev.size, time);
	}
}

static
void port_event(alsa_seqmidi_t *self, snd_seq_event_t *ev)
{
	const snd_seq_addr_t addr = ev->data.addr;

	if (addr.client == self->client_id)
		return;

	if (ev->type == SND_SEQ_EVENT_PORT_START || ev->type == SND_SEQ_EVENT_PORT_CHANGE) {
		/* realtime context: never block or abort here */
		if (jack_ringbuffer_write_space(self->port_add) < sizeof(addr)) {
			error_log("alsa_seqmidi: port announcement queue full, ignoring %d:%d", addr.client, addr.port);
			return;
		}

		debug_log("port_event: add/change %d:%d", addr.client, addr.port);
		jack_ringbuffer_write(self->port_add, (char*)&addr, sizeof(addr));
		sem_post(&self->port_sem);
	} else if (ev->type == SND_SEQ_EVENT_PORT_EXIT) {
		debug_log("port_event: del %d:%d", addr.client, addr.port);
		port_setdead(self->stream[PORT_INPUT].ports, addr);
		port_setdead(self->stream[PORT_OUTPUT].ports, addr);
	}
}

static
void input_event(alsa_seqmidi_t *self, snd_seq_event_t *alsa_event, struct process_info* info)
{
	jack_midi_data_t data[MAX_EVENT_SIZE];
	stream_t *str = &self->stream[PORT_INPUT];
	long size;
	int64_t alsa_time;
	int64_t event_frame;
	port_t *port;

	port = port_get(str->ports, alsa_event->source);
	if (!port)
		return;

	/*
	 * RPNs, NRPNs, Bank Change, etc. need special handling
	 * but seems, ALSA does it for us already.
	 */
	snd_midi_event_reset_decode(str->codec);
	if ((size = snd_midi_event_decode(str->codec, data, sizeof(data), alsa_event))<0)
		return;

	// fixup NoteOn with vel 0
	if ((data[0] & 0xF0) == 0x90 && data[2] == 0x00) {
		data[0] = 0x80 + (data[0] & 0x0F);
		data[2] = 0x40;
	}

	need_alsa_time(self, info);
	alsa_time = alsa_event->time.time.tv_sec * NSEC_PER_SEC + alsa_event->time.time.tv_nsec;
	// the frame it was at JACK's clock when it arrived, one period later
	event_frame = (int32_t)(jack_time_to_frames(self->jack,
			info->jack_time - (info->alsa_time - alsa_time) / NSEC_PER_USEC) - info->period_start);
	event_frame += info->nframes;

	debug_log("input: %d bytes at event_frame = %d", (int)size, (int)event_frame);

	if (event_frame >= info->nframes &&
	    jack_ringbuffer_write_space(port->early_events) >= (sizeof(alsa_midi_event_t) + size)) {
		alsa_midi_event_t ev;
		ev.time = event_frame + info->period_start;
		ev.size = size;
		jack_ringbuffer_write(port->early_events, (char*)&ev, sizeof(ev));
		jack_ringbuffer_write(port->early_events, (char*)data, size);
		debug_log("postponed to next frame +%d", (int) (event_frame - info->nframes));
		return;
	}

	if (event_frame < 0)
		event_frame = 0;
	else if (event_frame >= info->nframes)
		event_frame = info->nframes - 1;

	jack_midi_event_write(port->jack_buf, event_frame, data, size);
}

static
void alsa_seqmidi_read(alsa_midi_t *m, jack_nframes_t nframes)
{
	alsa_seqmidi_t *self = (alsa_seqmidi_t*) m;
	int res;
	snd_seq_event_t *event;
	struct process_info info;

	if (!self->keep_walking)
		return;

	set_process_info(&info, self, PORT_INPUT, nframes);
	jack_process(self, &info);

	while ((res = snd_seq_event_input(self->seq, &event))>0) {
		if (event->source.client == SND_SEQ_CLIENT_SYSTEM)
			port_event(self, event);
		else
			input_event(self, event, &info);
	}
}

/*
 * ============================ Output ==============================
 */

static
void do_jack_output(alsa_seqmidi_t *self, port_t *port, struct process_info* info)
{
	int nevents = jack_midi_get_event_count(port->jack_buf);
	int i;

	for (i=0; i<nevents; ++i) {
		jack_midi_event_t jack_event;
		out_head_t head;
		int32_t frame_offset;

		jack_midi_event_get(&jack_event, port->jack_buf, i);

		/* NOTE: in case of xrun it could become negative, so it is essential to use signed type! */
		frame_offset = (int32_t)(jack_event.time + info->period_start + info->nframes - info->cur_frames);
		if (frame_offset < 0) {
			frame_offset = info->nframes + jack_event.time;
			error_log("internal xrun detected: frame_offset = %d\n", (int)frame_offset);
		}

		head.due = jack_frames_to_time(self->jack, info->cur_frames + frame_offset);
		// keeps the order within the port
		if (head.due < port->last_out_time)
			head.due = port->last_out_time;
		else
			port->last_out_time = head.due;
		head.dest = port->remote;
		head.size = jack_event.size;

		if (jack_ringbuffer_write_space(self->out_ring) < sizeof(head) + head.size) {
			__atomic_fetch_add(&self->out_dropped, 1, __ATOMIC_RELAXED);
			continue;
		}
		jack_ringbuffer_write(self->out_ring, (char*)&head, sizeof(head));
		jack_ringbuffer_write(self->out_ring, (char*)jack_event.buffer, head.size);
		info->wrote = 1;
	}
}

static
void alsa_seqmidi_write(alsa_midi_t *m, jack_nframes_t nframes)
{
	alsa_seqmidi_t *self = (alsa_seqmidi_t*) m;
	struct process_info info;

	if (!self->keep_walking)
		return;

	set_process_info(&info, self, PORT_OUTPUT, nframes);
	jack_process(self, &info);
	if (info.wrote)
		sem_post(&self->out_sem);
}
