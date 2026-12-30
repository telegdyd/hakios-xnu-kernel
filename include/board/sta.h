/*
 * HakiOS: the station boundary.
 *
 * On one side whatever does the scanning and the joining with a radio: the station logic over
 * ath11k on the phone (kernel/lx in the repository). On the other whoever wants a network: the
 * Apple80211 requests of Darwin's Wi-Fi side, answered in bsd/dev/board/apple80211.c, and the
 * kernel's own join of the network it was given in a file (bsd/dev/board/wifi.c). Frames do
 * not pass here, and neither does "the link is up": those go through bsd/sys/board/net.h,
 * which the station side calls itself.
 *
 * Between the two stands board/sta.c: one thread, on which every call into the station
 * side is made, one at a time, and what the last scan heard, kept for whoever asks.
 *
 * Nothing but C's own types here: the station side is not compiled as XNU's code.
 */
#ifndef _SYS_HAKIOS_STA_H_
#define _SYS_HAKIOS_STA_H_

#include <stdbool.h>
#include <stdint.h>

#define HAKIOS_STA_ELEMENTS_MOST       2048

/* One access point, as a scan heard it. */
struct hakios_sta_bss {
	uint8_t bssid[6];
	uint8_t ssid[32], ssid_length;
	uint16_t frequency;                     /* MHz */
	int16_t rssi;                           /* dBm */
	uint16_t beacon_interval;               /* in units of 1024 microseconds */
	uint16_t capability;                    /* the beacon's capability field */
	uint32_t age_ms;                        /* how long ago it was last heard */
	uint16_t elements_length;               /* the beacon's information elements as received: who asks */
	uint8_t elements[HAKIOS_STA_ELEMENTS_MOST];    /* reads the network's protection out of them itself */
};

/* What to scan for. All zero: every channel, the radio's own way. */
struct hakios_sta_scan {
	uint8_t ssid[32], ssid_length;          /* ask for this network by name (a hidden one answers only then) */
	uint8_t extra_ssids[10][32];
	uint8_t extra_ssid_lengths[10];
	uint8_t extra_ssid_count;
	uint16_t frequencies[128], frequency_count;     /* only these channels */
	bool passive;                           /* only listen */
	bool fast;                              /* fast/low-latency active dwell when permitted */
	uint16_t dwell_ms;                      /* on each channel; 0: the radio's own */
};

/* WPA2_PSK is Personal/automatic: prefer SAE in a transition BSS when a
 * password is supplied. WPA3_SAE additionally prohibits a PSK-only BSS.
 * OPEN selects OWE when its RSN is advertised; OWE explicitly requires it.
 * Neither passwordless request can downgrade a selected OWE BSS to plaintext. */
enum { HAKIOS_STA_OPEN, HAKIOS_STA_WPA2_PSK, HAKIOS_STA_WPA3_SAE, HAKIOS_STA_OWE };

struct hakios_sta_join {
	uint8_t ssid[32], ssid_length;
	uint8_t bssid[6];                       /* all zero: the access point of that name heard best */
	int security;
	uint8_t pmk[32];                        /* WPA2 with a passphrase: the key made of the passphrase and the name ... */
	uint8_t passphrase[64], passphrase_length;      /* ... or, if this is not empty, the passphrase itself */
};

enum hakios_sta_phase { HAKIOS_STA_OFF, HAKIOS_STA_IDLE, HAKIOS_STA_SCANNING, HAKIOS_STA_JOINING, HAKIOS_STA_JOINED };

/* How the network joined last was lost by itself. */
enum hakios_sta_loss {
	HAKIOS_STA_LOSS_NONE,                  /* it was not (or it was left when asked) */
	HAKIOS_STA_LOSS_DEAUTH,                /* the access point deauthenticated us, with `reason` */
	HAKIOS_STA_LOSS_DISASSOC,              /* ... disassociated us, with `reason` */
	HAKIOS_STA_LOSS_BEACONS,               /* its beacons stopped and it did not answer the radio's probes */
};

struct hakios_sta_state {
	enum hakios_sta_phase phase;
	struct hakios_sta_bss bss;             /* the network joined or being joined */
	int last_error;                         /* why the last join failed or the network was lost (an errno); 0: it was not */
	enum hakios_sta_loss loss;             /* ... and if it was lost, how */
	uint16_t reason;                        /* the 802.11 reason code the access point gave (DEAUTH, DISASSOC); else 0 */
	int security;                          /* negotiated HAKIOS_STA_* AKM while joining/joined */
	/* how the network joined is heard and spoken to now, as the radio last said (signal()); 0: not known */
	int16_t noise;                          /* dBm: the noise floor the radio measures its signal against */
	uint32_t tx_kbps;                       /* the rate frames are sent at */
	uint8_t tx_mcs, tx_nss;                 /* ... as an MCS index and spatial streams (both 0 for a legacy rate) */
	uint8_t tx_kind;                        /* HAKIOS_STA_RATE_* */
	uint16_t tx_mhz;                        /* the channel width it is sent on */
	char country[2];                        /* the regulatory domain the radio keeps to, its ISO code ("00": the world's) */
};

enum { HAKIOS_STA_RATE_LEGACY, HAKIOS_STA_RATE_HT, HAKIOS_STA_RATE_VHT, HAKIOS_STA_RATE_HE };

#define HAKIOS_STA_CHANNEL_PASSIVE     1u      /* the radio may only listen there */
#define HAKIOS_STA_CHANNEL_RADAR       2u      /* ... and has to look out for radar */

struct hakios_sta_channel {
	uint16_t frequency;                     /* MHz */
	uint16_t flags;
};

/*
 * What the station side supplies. All but state() are called on one thread, one at a time, and
 * may take as long as the thing takes: scan() returns when the scan is over, join() when frames
 * can pass or it is known why not. Each gives 0 or an errno.
 */
struct hakios_sta_ops {
	int (*power)(bool on);                  /* off: leave the network, stop the radio; on: start it */
	int (*scan)(const struct hakios_sta_scan *what);
	void (*heard)(void (*each)(const struct hakios_sta_bss *bss, void *context), void *context);   /* by the last scan */
	int (*join)(const struct hakios_sta_join *what);
	int (*leave)(void);
	void (*state)(struct hakios_sta_state *state);         /* on any thread; does not sleep */
	unsigned (*channels)(struct hakios_sta_channel *channels, unsigned most);      /* what the radio may tune to */
	/* asked (two letters, or NULL only to read): the radio into that country, returning once its domain is in
	 * force; now (or NULL): the country of the domain in force, two letters (zero: none yet) */
	int (*country)(const char *asked, char *now);
	/* the network joined: how strongly it is heard now, in dBm, as the radio measures it (may be NULL; may sleep, on
	 * the one thread like the rest). 0, or an errno: then whoever asks goes by state()'s, the last beacon's */
	int (*signal)(int *dbm);
	void (*cancel_scan)(void);              /* wake an in-flight scan() from any thread; must not sleep */
	void (*clear_cache)(void);              /* clear the driver's BSS cache */
	uint8_t address[6];
};

/* What happens, said to whoever listens (the Apple80211 side). */
enum hakios_sta_event {
	HAKIOS_STA_POWER,                      /* status: 1 on, 0 off */
	HAKIOS_STA_SCAN_DONE,                  /* status: 0, or the scan's errno */
	HAKIOS_STA_JOIN_DONE,                  /* status: 0, or the join's errno */
	HAKIOS_STA_LINK,                       /* status: 1 a network is joined, 0 it has been left when asked,
	                                         * an errno: it was lost (state() says how: loss, reason) */
	HAKIOS_STA_SIGNAL,                     /* status: dBm of the network joined, once a second while joined */
	HAKIOS_STA_COUNTRY,                    /* status: 0; the country in force is another one now */
};

#ifdef KERNEL
/* ---- the station side ---- */
void     hakios_sta_attach(const struct hakios_sta_ops *ops);         /* NULL: it is going away (waits for a call under way) */
void     hakios_sta_lost(int error);                                   /* the network joined is gone by itself */
void     hakios_sta_restart(void);                                     /* the radio's firmware is gone: off and on again */

/* ---- who wants a network: each asks and returns; the outcome is an event. 0, or an errno ---- */
bool     hakios_sta_present(void);
int      hakios_sta_ask_power(bool on);
int      hakios_sta_ask_scan(const struct hakios_sta_scan *what);
int      hakios_sta_abort_scan(void);
int      hakios_sta_clear_cache(void);
int      hakios_sta_ask_join(const struct hakios_sta_join *what);     /* Darwin's (Apple80211) */
/* ... and joined again whenever the radio is turned on, until some other network is asked for (the kernel's) */
int      hakios_sta_ask_join_standing(const struct hakios_sta_join *what);
/*
 * While JOIN_DONE is told: whether the join that is over was asked for with hakios_sta_ask_join(). Not when it was the
 * standing network's, or one this layer asked for itself (the standing network again after a join that failed, after
 * it was lost, or as the radio came on), which Darwin knows nothing of.
 */
bool     hakios_sta_join_by_darwin(void);
int      hakios_sta_ask_leave(void);
int      hakios_sta_ask_country(const char *code);                     /* two letters; the channels follow it */
bool     hakios_sta_country(char *code);                               /* the country in force: two letters, or false */
bool     hakios_sta_busy(void);                                        /* something asked for is not over yet */
uint64_t hakios_sta_scan_generation(void);                              /* completed scan snapshots, independent of other queued work */
bool     hakios_sta_powered(void);
/* the `index`th access point the last scan heard: true, or false when there are not that many */
bool     hakios_sta_heard(unsigned index, struct hakios_sta_bss *bss);
void     hakios_sta_state(struct hakios_sta_state *state);
unsigned hakios_sta_channels(struct hakios_sta_channel *channels, unsigned most);
bool     hakios_sta_address(uint8_t *address);

/* ---- the listener: board/apple80211.c ---- */
void     hakios_apple80211_event(enum hakios_sta_event event, int status);
void     hakios_apple80211_summary(void);                              /* what was asked in this run, to the log */
#endif

#endif
