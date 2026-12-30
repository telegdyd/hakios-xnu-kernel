#!/usr/bin/env python3
"""Prepare build copies for the clock accessor and deferred monitor statistics.

The pinned upstream source remains untouched. Only a structure member's name
changes; its declaration and accesses must agree in every translation unit.
The monitor-status timer is serviced on existing PCI worker wakes. A country the host asked for is not
intersected with the board data's domain (reg.c). WMI_WOW_ENABLE's
flags come from lx_bus.c (the DRV sleep flag). A tx completion without a frame, and a frame without one, are said in full,
and when a frame was given to the radio is kept with it (lx_tx.c). Protocol
timers, including fragment expiry and connection loss, keep their deadlines.
"""
from pathlib import Path
import sys

source, output = map(Path, sys.argv[1:])
output.mkdir(parents=True, exist_ok=True)
common = source.parent / 'spectral_common.h'
common_output = output.parent / common.name
if not common_output.exists() or common_output.read_bytes() != common.read_bytes():
    common_output.write_bytes(common.read_bytes())
for path in source.iterdir():
    if not path.is_file():
        continue
    data = path.read_bytes()
    if path.name == 'core.h':
        old = b'unsigned long jiffies;'
        assert data.count(old) == 1, 'ath11k timestamp declaration changed'
        data = data.replace(old, b'unsigned long timestamp_jiffies;')
        # when a frame was given to the radio (lx_tx.c); ATH11K_SKB_CB() checks that it has room
        old = b'\tu32 cipher;\n\tstruct ath11k *ar;\n\tstruct ieee80211_vif *vif;\n} __packed;\n'
        assert data.count(old) == 1, 'ath11k frame record changed'
        data = data.replace(old, old.replace(b'} __packed', b'\tu64 lx_given_ns;\n} __packed'))
    data = data.replace(b'->jiffies', b'->timestamp_jiffies')
    if path.name == 'dp_rx.c':
        old = b'timer_setup(&ar->ab->mon_reap_timer,\n\t\t\t    ath11k_dp_service_mon_ring, 0);'
        assert data.count(old) == 1, 'ath11k monitor timer initialization changed'
        data = data.replace(old, old + b'\n\t\tlx_timer_defer(&ar->ab->mon_reap_timer);')
    if path.name == 'wmi.c':
        # WMI_WOW_ENABLE's flags from lx_bus.c (lx_wow_enable_flags: the DRV sleep flag the firmware needs to wake the
        # host from WoW when the link sleeps held by the audio DSP); upstream sends 0
        old = b'\tcmd->pause_iface_config = WOW_IFACE_PAUSE_ENABLED;\n'
        assert data.count(old) == 1, 'ath11k WoW enable command changed'
        data = data.replace(old, old + b'\t{ extern u32 lx_wow_enable_flags(void); cmd->flags = lx_wow_enable_flags(); }\n')
        # each event seen by lx_bus.c (lx_wmi_event: the chip's own record of its sleep)
        old = b'\tif (skb_pull(skb, sizeof(struct wmi_cmd_hdr)) == NULL)\n\t\tgoto out;\n\n\tswitch (id) {\n'
        assert data.count(old) == 1, 'ath11k WMI event dispatch changed'
        data = data.replace(old, old.replace(b'\n\tswitch', b'\n\t{ extern void lx_wmi_event(u32 id, const void *data, u32 length); '
                                             b'lx_wmi_event(id, skb->data, skb->len); }\n\n\tswitch'))
    if path.name == 'wow.c':
        old = b'bitmap = WMI_HW_DATA_FILTER_DROP_NON_ICMPV6_MC |\n\t\t\tWMI_HW_DATA_FILTER_DROP_NON_ARP_BC;'
        assert data.count(old) == 1, 'ath11k WoW receive filter changed'
        # Hakios PCIe attaches only the 17cb:1103 endpoint. Its firmware fails IPv6
        # neighbor discovery in WoW with the multicast filter set.
        data = data.replace(old, old + (
            b'\n\t\tif (ar->ab->hif.bus == ATH11K_BUS_PCI)'
            b'\n\t\t\tbitmap &= ~WMI_HW_DATA_FILTER_DROP_NON_ICMPV6_MC;'
        ))
    if path.name == 'reg.c':
        # A country the host asked for (ath11k_reg_set_cc() keeps it in ar->alpha2: wifid's, or the beacons' 802.11d
        # one, lx_80211.c) is the firmware's domain for that country as it is. Upstream intersects every domain after
        # the first with the board data's (US on the NE2213): Europe's channels 12 and 13 at 2.4 GHz and most of
        # 6 GHz would never be used, and a network on 13 is never heard. Other domain changes keep upstream's rule.
        old = (b'\t    !ath11k_reg_is_world_alpha((char *)reg_info->alpha2))\n'
               b'\t\tintersect = true;\n')
        assert data.count(old) == 1, 'ath11k regulatory intersection changed'
        data = data.replace(old, (b'\t    !ath11k_reg_is_world_alpha((char *)reg_info->alpha2))\n'
                                  b'\t\tintersect = memcmp(ab->pdevs[pdev_idx].ar->alpha2, reg_info->alpha2, 2) != 0;\n'))
    if path.name == 'dp_tx.c':
        # What a completion that fits no frame looked like. In 3 of some 210 boots one came, and in the two that dozed a frame
        # stayed pending from then on: every doze refused, every system sleep without SoC sleep (2026-12-27).
        old = (b'\t\t\tath11k_warn(ab, "tx completion for unknown msdu_id %d\\n",\n\t\t\t\t    msdu_id);\n'
               b'\t\t\tspin_unlock(&tx_ring->tx_idr_lock);\n')
        assert data.count(old) == 1, 'ath11k tx completion handler changed'
        data = data.replace(old, old + (
            b'\t\t\tdesc = (u32 *)tx_status;\n'
            b'\t\t\tath11k_warn(ab, "tx completion %d of %d (ring at %u, head %u): %08x %08x %08x %08x %08x %08x %08x %08x\\n",\n'
            b'\t\t\t\t    tx_ring->tx_status_tail, tx_ring->tx_status_head, status_ring->u.dst_ring.tp,\n'
            b'\t\t\t\t    status_ring->u.dst_ring.cached_hp, desc[0], desc[1], desc[2], desc[3], desc[4], desc[5],\n'
            b'\t\t\t\t    desc[6], desc[7]);\n'))
        # when a frame is given to the radio: lx_tx.c gives up what is never answered for
        old = b'\tskb_cb->vif = arvif->vif;\n\tskb_cb->ar = ar;\n\n\thal_ring_id'
        assert data.count(old) == 1, 'ath11k transmit changed'
        data = data.replace(old, old.replace(b'\n\n\thal', b'\n\tskb_cb->lx_given_ns = lx_os_continuous_nanoseconds();\n\n\thal'))
        old = b'int ath11k_dp_tx(struct ath11k *ar, struct ath11k_vif *arvif,\n'
        assert data.count(old) == 1, 'ath11k transmit changed'
        data = data.replace(old, b'extern unsigned long long lx_os_continuous_nanoseconds(void);\n\n' + old)
    if path.name == 'mac.c':
        # and which frames a flush waited for in vain
        old = b'static int ath11k_mac_flush_tx_complete(struct ath11k *ar)\n{\n'
        assert data.count(old) == 1, 'ath11k flush changed'
        data = data.replace(old, (
            b'static int lx_tx_left(int id, void *thing, void *data)\n{\n'
            b'\tstatic const char digit[] = "0123456789abcdef";\n'
            b'\tstruct sk_buff *skb = thing;\n\tstruct ath11k *ar = data;\n\tchar text[2 * 48 + 1];\n\tu32 n = 0;\n\n'
            b'\tfor (; n < 48 && n < skb->len; n++) {\n'
            b'\t\ttext[2 * n] = digit[skb->data[n] >> 4];\n\t\ttext[2 * n + 1] = digit[skb->data[n] & 15];\n\t}\n\ttext[2 * n] = 0;\n'
            b'\tath11k_warn(ar->ab, "tx frame %d left: %u bytes, queue %u: %s\\n", id, skb->len, skb_get_queue_mapping(skb), text);\n'
            b'\treturn 0;\n}\n\n') + old)
        old = (b'\t\tath11k_warn(ar->ab, "failed to flush transmit queue, data pkts pending %d\\n",\n'
               b'\t\t\t    atomic_read(&ar->dp.num_tx_pending));\n')
        assert data.count(old) == 1, 'ath11k flush message changed'
        data = data.replace(old, old + (
            b'\t\tfor (int i = 0; i < ar->ab->hw_params.hal_params->num_tx_rings; i++) {\n'
            b'\t\t\tstruct dp_tx_ring *ring = &ar->ab->dp.tx_ring[i];\n'
            b'\t\t\tstruct hal_srng *srng = &ar->ab->hal.srng_list[ring->tcl_comp_ring.ring_id];\n\n'
            b'\t\t\tath11k_warn(ar->ab, "tx ring %d: completions at %u, the radio\'s head %u\\n", i, srng->u.dst_ring.tp,\n'
            b'\t\t\t\t    READ_ONCE(*srng->u.dst_ring.hp_addr));\n'
            b'\t\t\tspin_lock_bh(&ring->tx_idr_lock);\n'
            b'\t\t\tidr_for_each(&ring->txbuf_idr, lx_tx_left, ar);\n'
            b'\t\t\tspin_unlock_bh(&ring->tx_idr_lock);\n\t\t}\n'))
    target = output / path.name
    if not target.exists() or target.read_bytes() != data:
        target.write_bytes(data)
