/*
 * The vibration motor on a PMIC's own haptics block: a PM8350B's ("qcom,hv-haptics", Qualcomm's HAP520), three
 * peripherals in a row on SPMI -- HAPTICS_CFG, HAPTICS_PATTERN and HBOOST -- with the boost that drives the motor
 * switched on and off by the PMIC's sequencer (PBS), asked through two bytes of an SDAM. Included by board/haptic.c,
 * which takes this instead of the AW86927 for a board that lists "haptic-pm8350b"; what Darwin plays (haptic=5) is
 * turned into taps and vibrations there, the same for both.
 *
 * Where the block is and the motor's numbers: the board's haptic-pmic { }, from Android's device tree
 * (qcom,hv-haptics@f000 under the PM8350B). The registers and the order Android writes them in: Qualcomm's
 * drivers/input/misc/qcom-hv-haptics.c of the SM8450 vendor kernel. As Android plays:
 *
 *   a tap        its effect 0: the eight samples of the board's tap-pattern from PATTERN1, each one period of
 *                effect-period-us, auto-resonance off, no brake, at the effects' VMAX (effect-vmax-mv) -- here
 *                scaled by how loud Darwin's waveform is; stopped once the eight periods are over
 *   a vibration  its constant effect: DIRECT_PLAY at vmax-mv, the amplitude how loud Darwin's waveform is,
 *                auto-resonance on, the closed-loop brake (brake-pattern) when it stops
 *   the boost    on once a play has started (SDAM 0x42 = 1, then 0xe5 = 1: PBS runs its sequence), off two seconds
 *                after the last play stopped (0x42 = 2); while it is on, VREG ready forced for the next play and
 *                the RC clock's calibration started anew (Android's SW_CTRL_HBST and TOGGLE_CAL_RC_CLK for HAP520)
 *
 * Levels as haptic.c's: 1 and 2 look (the arbiter's channels and who may write through them, the revisions, the
 * registers), 3 configures, 4 plays one tap, 5 is the motor for Darwin. Every write goes to a register of a list,
 * through the channel checked to be that peripheral's, and is read back (all but the fault clear, the play register
 * and the PBS trigger, which do not keep what is written). A short circuit the block reports, a write that fails or
 * does not read back, and nothing more is played for the rest of the run. At the run's end the play is stopped and
 * the boost let go.
 */

#define PM_CFG_REVISION1        0x00            /* [0] REVISION1, [1] REVISION2 (2: HAP520) */
#define PM_CFG_FAULT_STATUS     0x0c            /* [2] short circuit, [1] auto-resonance error, [0] power not ready */
#define PM_CFG_EN_CTL           0x46            /* [7] the module on */
#define PM_CFG_VMAX             0x48            /* 50 mV a step */
#define PM_CFG_DRV_WF_SEL       0x49            /* [1:0] the drive's shape: 1 sine */
#define PM_CFG_SPMI_PLAY        0x4c            /* [7] play, [3] brake, [2:0] the source */
#define  PLAY_GO                0x80
#define  PLAY_BRAKE             0x08
#define  SRC_DIRECT             1
#define  SRC_PATTERN1           2
#define PM_CFG_BRAKE_MODE       0x50            /* [7:6] the mode (1 closed loop), [3:2] sine gain, [1:0] shape */
#define PM_CFG_TLRA_OL_HIGH     0x5c            /* the motor's period, 5 us a step: [3:0] high, then low */
#define PM_CFG_TLRA_OL_LOW      0x5d
#define PM_CFG_AUTORES          0x63            /* [7] auto-resonance */
#define PM_CFG_FAULT_CLR        0x66
#define PM_CFG_VSET             0x68            /* [0] VREG ready forced */
#define PM_CFG_CAL_EN           0x72            /* [3:2] the RC clock's calibration: 0 off, 1 automatic */
#define PM_PTN_REVISION2        0x01
#define PM_PTN_DIRECT_PLAY      0x26            /* the amplitude, 0..255 of VMAX */
#define PM_PTN_PTRN1_TLRA_MSB   0x30
#define PM_PTN_PTRN1_TLRA_LSB   0x31
#define PM_PTN_PTRN1_CFG        0x34            /* eight samples of three: period, amplitude [8], amplitude [7:0] */
#define PM_PTN_BRAKE_AMP        0x70            /* eight brake samples */
#define PM_HBST_STATUS4         0x0b            /* [0] still busy */
#define PM_HBST_VREG_EN         0x46            /* [7] on */
#define PM_HBST_CLAMP           0x70            /* [0] VMAX clamped at 5 V */
#define PM_SDAM_PBS_ARG         0x42            /* 1 on, 2 off */
#define PM_SDAM_PBS_TRIG        0xe5            /* 1: PBS runs it */

#define PM_TOP                  255             /* a gain: the full amplitude of VMAX */
#define PM_BOOST_OFF_US         2000000ull      /* Android's BOOST_VREG_OFF_DELAY_SECONDS */
#define PM_SAMPLES              8

struct pm_peripheral {
	const char *    name;
	uint16_t        id;             /* slave << 8 | peripheral */
	uint16_t        channel;
	bool            found, writable;
	vm_offset_t     write;
};

static struct hakios_spmi pm_arb;
static struct pm_peripheral pm_cfg = { .name = "HAPTICS_CFG" }, pm_ptn = { .name = "HAPTICS_PATTERN" },
    pm_hbst = { .name = "HBOOST" }, pm_sdam = { .name = "the boost's SDAM" };
static bool pm_clamped_5v, pm_boost_on;
static uint64_t pm_boost_off_at;                /* when the boost is let go: 0, not to be */
static uint64_t pm_tap_end;                     /* when the tap playing now is over: 0, none */
static unsigned pm_playing;                     /* 0 nothing, 1 a tap, 2 a vibration */
static unsigned pm_skipped;                     /* plays not made: the boost not ready in time */
static unsigned pm_boost_said, pm_gain_said;    /* the boost's switches and the amplitude's changes said (the first 40 each) */

#define PM_BOARD                (hakios_board()->haptic_pmic)

static void
pm_lock(void)
{
	if (!leaving) {
		hakios_spmi_lock();
	}
}

static void
pm_unlock(void)
{
	if (!leaving) {
		hakios_spmi_unlock();
	}
}

/* `count' (1 to 8) registers from `reg' on; a dropped transfer asked for again, twice at most */
static const char *
pm_read(const struct pm_peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	const char *problem = "no channel";

	for (int tries = 0; p->found && tries < 3; tries++) {
		pm_lock();
		problem = hakios_spmi_read(hakios_spmi_observer(&pm_arb, p->channel), reg, bytes, count);
		pm_unlock();
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

static bool
pm_get(const struct pm_peripheral *p, uint8_t reg, uint8_t *value)
{
	const char *problem = pm_read(p, reg, value, 1);

	if (problem != NULL) {
		say("haptic: reading 0x%02x of %s: %s\n", reg, p->name, problem);
		return false;
	}
	return true;
}

static void pm_give_up(const char *why);

/* the registers this driver writes, each peripheral's */
static bool
pm_writable(const struct pm_peripheral *p, uint8_t reg)
{
	if (p == &pm_cfg) {
		return reg == PM_CFG_VMAX || reg == PM_CFG_DRV_WF_SEL || reg == PM_CFG_SPMI_PLAY || reg == PM_CFG_BRAKE_MODE ||
		       reg == PM_CFG_TLRA_OL_HIGH || reg == PM_CFG_TLRA_OL_LOW || reg == PM_CFG_AUTORES || reg == PM_CFG_FAULT_CLR ||
		       reg == PM_CFG_VSET || reg == PM_CFG_CAL_EN;
	}
	if (p == &pm_ptn) {
		return reg == PM_PTN_DIRECT_PLAY || reg == PM_PTN_PTRN1_TLRA_MSB || reg == PM_PTN_PTRN1_TLRA_LSB ||
		       (reg >= PM_PTN_PTRN1_CFG && reg < PM_PTN_PTRN1_CFG + 3 * PM_SAMPLES) ||
		       (reg >= PM_PTN_BRAKE_AMP && reg < PM_PTN_BRAKE_AMP + PM_SAMPLES);
	}
	return p == &pm_sdam && (reg == PM_SDAM_PBS_ARG || reg == PM_SDAM_PBS_TRIG);
}

/*
 * One register written (`check': and read back): false, and nothing more written for the run, if it may not be,
 * cannot be or does not read back. `stopping': the way to silence, made even after the driver has given up.
 */
static bool
pm_write(struct pm_peripheral *p, uint8_t reg, uint8_t value, bool check, bool stopping)
{
	const char *problem = NULL;
	uint8_t back = 0;

	if (leaving && !stopping) {
		return false;           /* (the run's end has stopped it: the service, still going, plays nothing more) */
	}
	if ((broken && !stopping) || !pm_writable(p, reg) || !p->writable || p->write == 0) {
		if (!broken) {
			pm_give_up("a write that may not be made");
		}
		return false;
	}
	if (SPMI_ID_OF(hakios_spmi_channel_map(&pm_arb, p->channel)) != p->id) {
		pm_give_up("the arbiter's channel is no longer the peripheral's");
		return false;
	}
	for (int tries = 0; tries < 3; tries++) {
		pm_lock();
		problem = hakios_spmi_write(p->write, reg, value);
		pm_unlock();
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	if (problem == NULL && check) {
		problem = pm_read(p, reg, &back, 1);
	}
	if (problem != NULL) {
		say("haptic: %s 0x%02x <- 0x%02x: %s\n", p->name, reg, value, problem);
		pm_give_up("a write that failed");
		return false;
	}
	if (check && back != value) {
		say("haptic: %s 0x%02x <- 0x%02x, but it reads 0x%02x\n", p->name, reg, value, back);
		pm_give_up("a register that did not read back as written");
		return false;
	}
	return true;
}

static bool
pm_put(struct pm_peripheral *p, uint8_t reg, uint8_t value)
{
	return pm_write(p, reg, value, true, false);
}

/* only the bits of `mask' */
static bool
pm_put_bits(struct pm_peripheral *p, uint8_t reg, uint8_t mask, uint8_t value)
{
	uint8_t now;

	if (!pm_get(p, reg, &now)) {
		pm_give_up("a read that failed");
		return false;
	}
	return (now & mask) == (value & mask) || pm_put(p, reg, (uint8_t)((now & ~mask) | (value & mask)));
}

/* the boost on or off, as Android asks PBS for it */
static bool
pm_boost(bool on, bool stopping)
{
	if (pm_boost_on == on) {
		return true;
	}
	if (pm_boost_said++ < 40) {
		say("haptic: the boost is asked %s (PBS)\n", on ? "on" : "off");
	}
	if (!pm_write(&pm_sdam, PM_SDAM_PBS_ARG, on ? 1 : 2, true, stopping) ||
	    !pm_write(&pm_sdam, PM_SDAM_PBS_TRIG, 1, false, stopping)) {
		return false;
	}
	pm_boost_on = on;
	pm_boost_off_at = 0;
	return true;
}

static void
pm_give_up(const char *why)
{
	if (broken) {
		return;
	}
	broken = true;
	say("haptic: %s: THE PLAY IS STOPPED, the boost let go, and nothing more is played\n", why);
	if (pm_cfg.writable && pm_cfg.write != 0) {
		(void)pm_write(&pm_cfg, PM_CFG_SPMI_PLAY, 0, false, true);
	}
	if (pm_sdam.writable && pm_sdam.write != 0) {
		(void)pm_boost(false, true);
	}
	pm_playing = 0;
}

static void
pm_find(struct pm_peripheral *p)
{
	for (uint32_t n = 0; n < pm_arb.channels; n++) {
		uint32_t map = hakios_spmi_channel_map(&pm_arb, n), owner;

		if (map == 0 || SPMI_ID_OF(map) != p->id) {
			continue;
		}
		owner = hakios_spmi_channel_owner(&pm_arb, n);
		say("haptic: channel %u is %s (%#x); written by system %u%s\n", n, p->name, map, owner,
		    owner == pm_arb.system ? ", which is us" : "");
		if (!p->found || owner == pm_arb.system) {
			p->found = true;
			p->channel = (uint16_t)n;
			p->writable = owner == pm_arb.system;
		}
	}
	if (!p->found) {
		say("haptic: no channel of the arbiter is %s (%#x)\n", p->name, p->id);
	}
}

static void
pm_show(struct pm_peripheral *p, unsigned from, unsigned to)
{
	for (unsigned base = from; base < to; base += 16) {
		uint8_t r[16];

		if (pm_read(p, (uint8_t)base, r, 8) != NULL || pm_read(p, (uint8_t)(base + 8), r + 8, 8) != NULL) {
			say("haptic: %s 0x%02x.. NOT READ\n", p->name, base);
			return;
		}
		say("haptic: %s 0x%02x: %02x %02x %02x %02x %02x %02x %02x %02x  %02x %02x %02x %02x %02x %02x %02x %02x\n",
		    p->name, base, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
	}
}

/* the arbiter, the four peripherals' channels, and whether this is a HAP520: false, and nothing is written */
static bool
pm_look(void)
{
	uint8_t cfg_rev[2] = { 0, 0 }, ptn_rev = 0, hbst_rev[2] = { 0, 0 }, enabled = 0;

	if (!hakios_spmi_map(&pm_arb)) {
		say("haptic: the PMIC arbiter is not one this driver knows (version %#x)\n", pm_arb.version);
		return false;
	}
	pm_cfg.id = PM_BOARD.base;
	pm_ptn.id = (uint16_t)(PM_BOARD.base + 1);
	pm_hbst.id = (uint16_t)(PM_BOARD.base + 2);
	pm_sdam.id = PM_BOARD.sdam;
	pm_find(&pm_cfg);
	pm_find(&pm_ptn);
	pm_find(&pm_hbst);
	pm_find(&pm_sdam);
	if (!pm_cfg.found || !pm_ptn.found || !pm_hbst.found || !pm_sdam.found) {
		return false;
	}
	if (pm_read(&pm_cfg, PM_CFG_REVISION1, cfg_rev, 2) != NULL || pm_read(&pm_ptn, PM_PTN_REVISION2, &ptn_rev, 1) != NULL ||
	    pm_read(&pm_hbst, 0x00, hbst_rev, 2) != NULL || pm_read(&pm_cfg, PM_CFG_EN_CTL, &enabled, 1) != NULL) {
		say("haptic: the block's revisions could not be read\n");
		return false;
	}
	say("haptic: HAPTICS_CFG revision %#x.%#x, HAPTICS_PATTERN %#x, HBOOST %#x; the module %s\n", cfg_rev[1], cfg_rev[0],
	    ptn_rev, hbst_rev[1] << 8 | hbst_rev[0], enabled & 0x80 ? "on" : "OFF");
	pm_show(&pm_cfg, 0x00, 0x80);
	pm_show(&pm_ptn, 0x00, 0x80);
	pm_show(&pm_hbst, 0x00, 0x80);
	if (cfg_rev[1] != 0x02 && ptn_rev != 0x02) {
		say("haptic: NOT A HAP520 (a PM8350B's): nothing is written\n");
		return false;
	}
	return true;
}

/* a period in us as the block counts it: its RC clock runs at 32 kHz scaled (Android's SLEEP_CLK_32K_SCALE), 5 us a step */
static uint16_t
pm_tlra(uint32_t us)
{
	return (uint16_t)(us * 1024ull / 1000 / 5);
}

static bool
pm_configure(void)
{
	uint8_t clamp = 0;
	uint16_t t;

	if (!pm_cfg.writable || !pm_ptn.writable || !pm_sdam.writable) {
		say("haptic: the arbiter does not let this system write %s: nothing is written\n", !pm_cfg.writable ? pm_cfg.name :
		    !pm_ptn.writable ? pm_ptn.name : pm_sdam.name);
		return false;
	}
	pm_cfg.write = hakios_spmi_map_write(&pm_arb, pm_cfg.channel);
	pm_ptn.write = hakios_spmi_map_write(&pm_arb, pm_ptn.channel);
	pm_sdam.write = hakios_spmi_map_write(&pm_arb, pm_sdam.channel);
	if (pm_get(&pm_hbst, PM_HBST_CLAMP, &clamp)) {
		pm_clamped_5v = clamp & 1;
	}
	say("haptic: Android's configuration is written (the motor's period %u us, its effects' %u us; VMAX %u mV, %u mV for "
	    "taps%s)\n", PM_BOARD.lra_period_us, PM_BOARD.effect_period_us, PM_BOARD.vmax_mv, PM_BOARD.effect_vmax_mv,
	    pm_clamped_5v ? "; clamped at 5 V" : "");
	if (!pm_put_bits(&pm_cfg, PM_CFG_DRV_WF_SEL, 0x13, 0x01) || !pm_put(&pm_cfg, PM_CFG_BRAKE_MODE, 0x41) ||
	    !pm_put_bits(&pm_cfg, PM_CFG_CAL_EN, 0x0c, 0x04)) {
		return false;
	}
	t = pm_tlra(PM_BOARD.lra_period_us);
	if (!pm_put(&pm_cfg, PM_CFG_TLRA_OL_HIGH, (uint8_t)((t >> 8) & 0x0f)) || !pm_put(&pm_cfg, PM_CFG_TLRA_OL_LOW, (uint8_t)t)) {
		return false;
	}
	t = pm_tlra(PM_BOARD.effect_period_us);
	if (!pm_put(&pm_ptn, PM_PTN_PTRN1_TLRA_MSB, (uint8_t)((t >> 8) & 0x0f)) || !pm_put(&pm_ptn, PM_PTN_PTRN1_TLRA_LSB, (uint8_t)t)) {
		return false;
	}
	for (unsigned i = 0; i < PM_SAMPLES; i++) {
		uint16_t amplitude = PM_BOARD.tap_pattern[i] & 0x1ff;

		if (!pm_put(&pm_ptn, (uint8_t)(PM_PTN_PTRN1_CFG + 3 * i), 0x00) ||
		    !pm_put(&pm_ptn, (uint8_t)(PM_PTN_PTRN1_CFG + 3 * i + 1), (uint8_t)(amplitude >> 8)) ||
		    !pm_put(&pm_ptn, (uint8_t)(PM_PTN_PTRN1_CFG + 3 * i + 2), (uint8_t)amplitude)) {
			return false;
		}
	}
	for (unsigned i = 0; i < PM_SAMPLES; i++) {
		if (!pm_put(&pm_ptn, (uint8_t)(PM_PTN_BRAKE_AMP + i), PM_BOARD.brake_pattern[i])) {
			return false;
		}
	}
	return true;
}

/* VMAX in mV, never above the clamp */
static bool
pm_vmax(uint32_t mv)
{
	if (pm_clamped_5v && mv > 5000) {
		mv = 5000;
	}
	return pm_put(&pm_cfg, PM_CFG_VMAX, (uint8_t)(mv / 50));
}

/* the boost idle and ready to be asked for again (Android: at most 20 ms) */
static bool
pm_boost_ready(void)
{
	for (int i = 0; i < 100; i++) {
		uint8_t en = 0xff, busy = 0xff;

		if (pm_boost_on) {
			return true;
		}
		if (pm_get(&pm_hbst, PM_HBST_VREG_EN, &en) && !(en & 0x80) && pm_get(&pm_hbst, PM_HBST_STATUS4, &busy) && !(busy & 1)) {
			return true;
		}
		delay(200);
	}
	return false;
}

static bool pm_stop(void);

/* a tap (`tap') or a vibration, at `gain' of PM_TOP */
static bool
pm_play(bool tap, uint8_t gain)
{
	uint8_t source = tap ? SRC_PATTERN1 : SRC_DIRECT | PLAY_BRAKE;

	if (pm_playing != 0 && !pm_stop()) {
		return false;
	}
	if (!pm_boost_ready()) {
		if (pm_skipped++ < 4) {
			say("haptic: the boost is not ready: this play is not made\n");
		}
		return true;
	}
	if (tap ? !pm_vmax(PM_BOARD.effect_vmax_mv * (uint32_t)gain / PM_TOP) || !pm_put_bits(&pm_cfg, PM_CFG_AUTORES, 0x80, 0x00) :
	    !pm_vmax(PM_BOARD.vmax_mv) || !pm_put(&pm_ptn, PM_PTN_DIRECT_PLAY, gain) || !pm_put_bits(&pm_cfg, PM_CFG_AUTORES, 0x80, 0x80)) {
		return false;
	}
	if (!pm_write(&pm_cfg, PM_CFG_FAULT_CLR, 0x07, false, false)) {
		return false;
	}
	if (pm_boost_on) {
		/* the boost on from the last play: VREG ready forced, and the RC clock's calibration started anew */
		if (!pm_put_bits(&pm_cfg, PM_CFG_VSET, 0x01, 0x01) || !pm_put_bits(&pm_cfg, PM_CFG_CAL_EN, 0x0c, 0x00) ||
		    !pm_put_bits(&pm_cfg, PM_CFG_CAL_EN, 0x0c, 0x04)) {
			return false;
		}
	} else if (!pm_put_bits(&pm_cfg, PM_CFG_VSET, 0x01, 0x00)) {
		return false;
	}
	if (!pm_write(&pm_cfg, PM_CFG_SPMI_PLAY, (uint8_t)(source | PLAY_GO), false, false) || !pm_boost(true, false)) {
		return false;
	}
	pm_playing = tap ? 1 : 2;
	pm_boost_off_at = 0;
	pm_tap_end = tap ? now_us() + (uint64_t)PM_SAMPLES * PM_BOARD.effect_period_us + 2000 : 0;
	return true;
}

static bool
pm_stop(void)
{
	uint8_t source = pm_playing == 2 ? SRC_DIRECT | PLAY_BRAKE : SRC_PATTERN1;

	if (pm_playing == 0) {
		return true;
	}
	pm_playing = 0;
	pm_tap_end = 0;
	if (!pm_write(&pm_cfg, PM_CFG_SPMI_PLAY, source, false, true)) {
		return false;
	}
	pm_boost_off_at = now_us() + PM_BOOST_OFF_US;
	return true;
}

/* each turn of the service: a tap over is stopped, the boost let go when it has been idle long enough */
static void
pm_tick(uint64_t now)
{
	if (pm_playing == 1 && now >= pm_tap_end) {
		(void)pm_stop();
	}
	if (pm_playing == 0 && pm_boost_on && pm_boost_off_at != 0 && now >= pm_boost_off_at) {
		(void)pm_boost(false, false);
	}
}

/* the block's faults: a short circuit gives up; the others Android clears before each play, and so does this */
static bool
pm_healthy(const char *when)
{
	uint8_t faults = 0;

	if (!pm_get(&pm_cfg, PM_CFG_FAULT_STATUS, &faults)) {
		pm_give_up("the faults could not be read");
		return false;
	}
	if (faults & 0x04) {
		say("haptic: %s: the block reports 0x%02x: SHORT CIRCUIT\n", when, faults);
		pm_give_up("a fault");
		return false;
	}
	return true;
}

/*
 * level 4: each way of playing once, every step said before it is taken (a step that resets the phone is the last
 * line): a tap, the boost let go; a vibration of 200 ms, stopped with the brake; the boost let go again.
 */
static void
pm_one_tap(void)
{
	say("haptic: step 1: one tap (Android's effect 0) at the effects' VMAX\n");
	if (!pm_healthy("before the tap") || !pm_play(true, PM_TOP)) {
		return;
	}
	while (pm_playing != 0 && !broken) {
		wait_ms(2);
		pm_tick(now_us());
	}
	(void)pm_healthy("after the tap");
	say("haptic: step 2: the tap has played; the boost is let go (PBS)\n");
	wait_ms(50);
	(void)pm_boost(false, false);
	wait_ms(500);
	say("haptic: step 3: the boost is off; a vibration of 200 ms (DIRECT_PLAY at 0x%02x)\n", PM_TOP);
	wait_ms(50);
	if (!pm_play(false, PM_TOP)) {
		return;
	}
	wait_ms(200);
	say("haptic: step 4: the vibration is stopped, with the brake\n");
	wait_ms(50);
	(void)pm_stop();
	wait_ms(500);
	(void)pm_healthy("after the vibration");
	say("haptic: step 5: stopped; the boost is let go (PBS)\n");
	wait_ms(50);
	(void)pm_boost(false, false);
	wait_ms(500);
	say("haptic: step 6: all played; the boost is off\n");
}

/* at the run's end and on a panic's way out */
static void
pm_quiesce(void)
{
	if (pm_cfg.write != 0 && pm_cfg.writable) {
		(void)pm_write(&pm_cfg, PM_CFG_SPMI_PLAY, 0, false, true);
	}
	pm_playing = 0;
	if (pm_sdam.write != 0 && pm_sdam.writable) {
		(void)pm_boost(false, true);
	}
}
