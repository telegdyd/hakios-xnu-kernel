#!/usr/bin/env python3
"""What the access point's frames ask of the chip, against a doze: production code, a driver that only answers when awake.

A key message, an SA Query or a block-ack request can come while the radio is being put to rest. The chip's firmware
crashed on the group's new key given to it just after (2026-12-30), so nothing may reach the driver unless the doze is
over and held off. No phone; ASan/UBSan.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
source = (root / 'kernel/lx/src/lx_80211.c').read_text()


def function(signature):
    start = source.index(signature)
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end] + '\n'


prefix = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ETH_ALEN 6
#define GFP_KERNEL 0
#define nitems(a) (sizeof(a)/sizeof((a)[0]))
#define __containerof(p,t,m) ((t *)((char *)(p)-offsetof(t,m)))
#define SET_KEY 1
#define DISABLE_KEY 2
#define WLAN_CIPHER_SUITE_TKIP 2
#define WLAN_CIPHER_SUITE_CCMP 4
#define IEEE80211_KEY_FLAG_PAIRWISE 1
#define NL80211_BAND_2GHZ 0
#define IEEE80211_STA_ASSOC 3
#define IEEE80211_TX_CTL_HW_80211_ENCAP 1
#define IEEE80211_SKB_CB(s) (&(s)->info)
#define CHECKSUM_PARTIAL 3
#define LX_TX_CSUM 0x100
#define LX_TX_TID(f) ((f) & 7)
#define LX_WPA_REPLY_MOST 256
#define lx_tell(...) ((void)0)
#define bzero(p,n) memset(p,0,n)
#define explicit_bzero(p,n) memset(p,0,n)
#define mutex_lock(p) ((void)(p))
#define mutex_unlock(p) ((void)(p))
enum { LX_WPA_NOTHING, LX_WPA_BAD, LX_WPA_ANSWER, LX_WPA_KEYS, LX_WPA_GROUP };
enum { IEEE80211_AMPDU_RX_START, IEEE80211_AMPDU_RX_STOP };
struct work_struct { int queued; };
struct ieee80211_hw { struct { int mtx; } *wiphy; unsigned max_rx_aggregation_subframes; };
struct ieee80211_key_conf { unsigned cipher, keyidx, keylen, iv_len, icv_len, flags; int link_id; uint8_t key[]; };
struct ieee80211_tx_info { struct { void *vif, *hw_key; } control; int band; unsigned flags; };
struct sk_buff { unsigned len, priority; int ip_summed; uint8_t *data; uint8_t bytes[512]; struct ieee80211_tx_info info; };
struct ieee80211_tx_control { void *sta; };
struct ieee80211_ampdu_params { void *sta; uint8_t tid; int action; uint16_t ssn, timeout, buf_size; bool amsdu; };
struct ops {
    void (*tx)(struct ieee80211_hw *, struct ieee80211_tx_control *, struct sk_buff *);
    int (*set_key)(struct ieee80211_hw *, int, void *, void *, struct ieee80211_key_conf *);
    int (*ampdu_action)(struct ieee80211_hw *, void *, struct ieee80211_ampdu_params *);
};
struct lx_wpa { int pmf; unsigned group_cipher, group_index, group_length, group_updated; uint8_t group[32]; };
struct lx_radio {
    struct lx_wpa wpa;
    uint64_t management_tx_pn;
    struct ieee80211_hw hw;
    struct { int mtx; } *wiphy;
    struct ops *ops;
    void *sta, *work;
    struct ieee80211_key_conf *pairwise_key, *group_key;
    struct { uint8_t addr[6]; } *vif;
    struct { struct { struct { int band; } *chan; } def; } *channel;
    struct { uint8_t address[6]; } target;
    int reached, handshake;
    bool joined;
    const char *handshake_why;
    struct work_struct answers_work, ba_work;
    struct sk_buff *answers[4];
    unsigned answers_n;
    bool group_new;
    unsigned ba_asked, ba_sessions, ba_refused;
    struct { bool start, active, amsdu; uint8_t token; uint16_t ssn, size, timeout; } ba[8];
    unsigned sent, sent_lost, sent_offloaded, sent_classed, eapol, rekeys;
};
static struct { volatile int state; volatile bool wanted; volatile unsigned calls; unsigned by_call; unsigned long long active_at; } doze;
static unsigned sent, keys, sessions, freed, woken, queued;
static char order[32];
static void did(char c) { size_t n=strlen(order); assert(n+1<sizeof(order)); order[n]=c; order[n+1]=0; }
/* the point of it all: the chip is given something only while it is awake, and held so */
static void chip(void) { assert(doze.state==0 && doze.calls>0); }
static bool joining;
static int locked;
static void lx_os_lock(void) { assert(!locked); locked=1; }
static void lx_os_unlock(void) { assert(locked); locked=0; }
static unsigned long long lx_os_nanoseconds(void) { return 1; }
static void lx_os_wakeup(const volatile void *p) { (void)p; }
/* the doze's thread, as whoever waits for it gives it the time: a doze being entered is entered, one asked to end ends */
static int lx_os_sleep(const volatile void *p, unsigned long long ns) {
    (void)p; (void)ns; assert(locked && doze.wanted && doze.state!=0);
    if (doze.state==1) doze.state=2; else { doze.state=0; doze.wanted=false; woken++; }
    return 0;
}
static void queue_work(void *q, struct work_struct *w) { (void)q; w->queued=1; queued++; }
static void *kzalloc(size_t n,int f) { (void)f; return calloc(1,n); }
static void kfree(void *p) { free(p); }
static struct sk_buff *dev_alloc_skb(unsigned n) { assert(n<=512); return calloc(1,sizeof(struct sk_buff)); }
static void skb_reserve(struct sk_buff *s,unsigned n) { s->data=s->bytes+n; }
static void *skb_put(struct sk_buff *s,unsigned n) { void *p=s->data+s->len; s->len+=n; assert(s->data+s->len<=s->bytes+512); return p; }
static void dev_kfree_skb_any(struct sk_buff *s) { freed++; free(s); }
static bool lx_wpa_robust(const uint8_t *f,unsigned n) { (void)f; (void)n; return false; }
static int said_next; static unsigned reply_next, updated_next;
static int lx_wpa_message(struct lx_wpa *w,const uint8_t *m,unsigned n,uint8_t *reply,unsigned *length,const char **why) {
    (void)m; (void)n; (void)why; assert(locked);
    memset(reply,0x5a,reply_next); *length=reply_next; w->group_updated=updated_next;
    if (updated_next) { w->group_index=w->group_index==1?2:1; w->group_cipher=4; w->group_length=16; w->group[0]++; }
    return said_next;
}
static void tx(struct ieee80211_hw *hw,struct ieee80211_tx_control *c,struct sk_buff *s) {
    (void)hw; (void)c; if (!joining) chip(); sent++; did('t'); free(s);
}
static int set_key(struct ieee80211_hw *hw,int cmd,void *vif,void *sta,struct ieee80211_key_conf *k) {
    (void)hw; (void)vif; (void)sta; (void)k; chip(); if (cmd==SET_KEY) { keys++; did('k'); } return 0;
}
static int ampdu_action(struct ieee80211_hw *hw,void *vif,struct ieee80211_ampdu_params *p) {
    (void)hw; (void)vif; (void)p; chip(); sessions++; did('b'); return 0;
}
"""

tests = r"""
static void run(struct work_struct *w,void (*f)(struct work_struct *)) { if (w->queued) { w->queued=0; f(w); } }
int main(void) {
    struct ops ops={tx,set_key,ampdu_action};
    struct lx_radio r={0};
    uint8_t frame[64]={0};
    r.ops=&ops; r.sta=&r; r.vif=calloc(1,sizeof(*r.vif)); r.wiphy=calloc(1,sizeof(*r.wiphy)); r.hw.wiphy=(void *)r.wiphy;
    memset(r.target.address,4,6); memcpy(frame+6,r.target.address,6);
    /* joining: the answer goes at once, on the thread that brought the message (the join holds the doze off itself) */
    joining=true; said_next=LX_WPA_ANSWER; reply_next=100;
    handshake_message(&r,frame,64);
    assert(sent==1 && !queued && r.handshake==LX_WPA_ANSWER);
    joining=false; r.joined=true; order[0]=0;
    /* joined: a new group key, with the chip awake, going to rest, and at rest: nothing on the receive path, then all of it */
    said_next=LX_WPA_GROUP; updated_next=1;
    for (int state=0; state<3; state++) {
        unsigned s=sent, k=keys, w=woken;
        doze.state=state; order[0]=0;
        handshake_message(&r,frame,64);
        assert(sent==s && keys==k && doze.state==state && r.answers_n==1 && r.answers_work.queued);
        run(&r.answers_work,answers_work_runs);
        assert(sent==s+1 && keys==k+1 && !strcmp(order,"tk"));		/* the answer, then the key */
        assert(woken==w+(state!=0) && doze.state==0 && doze.calls==0 && r.answers_n==0 && !r.group_new);
    }
    /* the same message once more (our answer was lost): answered, and no key given again */
    { unsigned k=keys; updated_next=0; doze.state=2; order[0]=0;
      handshake_message(&r,frame,64); run(&r.answers_work,answers_work_runs);
      assert(keys==k && !strcmp(order,"t")); }
    /* more than there is room for: kept to the room, none leaked */
    { unsigned f=freed, s=sent; for (int i=0;i<6;i++) handshake_message(&r,frame,64);
      assert(r.answers_n==4 && freed==f+2); run(&r.answers_work,answers_work_runs); assert(sent==s+4 && r.answers_n==0); }
    /* a block-ack request while the chip is at rest */
    doze.state=2; order[0]=0; r.reached=IEEE80211_STA_ASSOC; r.hw.max_rx_aggregation_subframes=64;
    r.ba_asked=1; r.ba[0].start=true; r.ba[0].size=64;
    ba_handle(&r.ba_work);
    assert(sessions==1 && !strcmp(order,"bt") && doze.calls==0 && doze.state==0);
    doze_call_begin("leave"); key_drop(&r,&r.group_key,false); doze_call_end();
    free(r.vif); free(r.wiphy);
    printf("answers: key messages and block ack against a doze: %u sent, %u keys, %u wakes pass\n",sent,keys,woken);
}
"""

with tempfile.TemporaryDirectory(prefix='hakios-answers-') as tmp:
    tmp = Path(tmp)
    code = prefix + ''.join(function(s) for s in (
        'static struct sk_buff *\nframe_new(', 'static void\nframe_send(', 'static uint8_t *\nmanagement(',
        'static void\ndoze_call_begin(', 'static void\ndoze_call_end(', 'static void\nanswer_later(',
        'static struct sk_buff *\nethernet_frame(', 'static void\nhandshake_message(', 'static void\nba_handle(',
        'static struct ieee80211_key_conf *\nkey_set(', 'static void\nkey_drop(', 'static void\ngroup_rekey(',
        'static void\nanswers_work_runs(')) + tests
    (tmp / 'test.c').write_text(code)
    subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                    '-Wno-unused-parameter', '-Wno-unused-function', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', str(tmp / 'test.c'), '-o', str(tmp / 'test')], check=True)
    subprocess.run([str(tmp / 'test')], check=True)
