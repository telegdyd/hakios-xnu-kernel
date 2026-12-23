/*
 * The phone's sensors -- accelerometer, gyroscope, magnetometer, ambient light, proximity, and the hub's step counter
 * and pick-up gesture -- as the kernel has them
 * from Qualcomm's sensor hub (SSC) on the audio DSP (board/ssc.c, boot-arg sensors=1 with adsp=1).
 *
 * The values are the hub's, in Android's frame of the device (x to the right of the screen held upright, y up along
 * it, z out of the screen) and Android's units: the acceleration in m/s^2 (gravity included: flat on its back the
 * phone reads about +9.8 on z), the rotation in rad/s (positive anticlockwise about the axis, seen from its tip), the
 * magnetic field in microtesla. `accuracy` is the hub's (0 unreliable, 1 low, 2 medium, 3 high). The light sensor's
 * v[0] is the illuminance in lux (v[1], v[2] what else the chip gives); the proximity sensor's v[0] is 1 near, 0 far,
 * and v[1] its raw reading (both whole numbers, not float bits). The step counter's v[0] is its steps since it was
 * started (float bits); the pick-up gesture's sample is one gesture (v[0]: the event's message number), its count how
 * many there have been.
 *
 * Which of them stream is up to their users: sysctl kern.hakios.sensors_wanted, a bit per sensor (HAKIOS_MOTION_*);
 * the accelerometer (the device's orientation), the light sensor (the display's brightness), the step counter and the
 * pick-up gesture (both counted all the time, as an iPhone's sensor processor counts them) at the start.
 *
 * The kernel computes nothing in floating point (it is built without it): each value is the hub's float as its
 * IEEE 754 bits, which a program reads back as a float (memcpy).
 *
 * sysctl kern.hakios.motion: the latest sample of each, as struct hakios_motion.
 */
#ifndef _SYS_HAKIOS_MOTION_H_
#define _SYS_HAKIOS_MOTION_H_

#include <stdbool.h>
#include <stdint.h>

#define HAKIOS_MOTION_VERSION   3

#define HAKIOS_MOTION_ACCEL     0
#define HAKIOS_MOTION_GYRO      1
#define HAKIOS_MOTION_MAG       2
#define HAKIOS_MOTION_LIGHT     3
#define HAKIOS_MOTION_PROXIMITY 4
#define HAKIOS_MOTION_STEPS     5
#define HAKIOS_MOTION_PICKUP    6
#define HAKIOS_MOTION_SENSORS   7

struct hakios_motion_sample {
	uint64_t time;                  /* mach_absolute_time() when the kernel had it */
	uint64_t hub_time;              /* the hub's own stamp (its timer: 19.2 MHz) */
	uint32_t v[3];                  /* x, y, z: float bits */
	int32_t accuracy;
	uint32_t count;                 /* samples of this sensor so far */
};

struct hakios_motion {
	uint32_t version;               /* HAKIOS_MOTION_VERSION */
	uint32_t streaming;             /* bit n: sensor n (HAKIOS_MOTION_*) is streaming */
	uint32_t found;                 /* bit n: the hub has sensor n */
	uint32_t rate[HAKIOS_MOTION_SENSORS];     /* the rate each runs at, as the hub said (Hz): float bits */
	struct hakios_motion_sample sample[HAKIOS_MOTION_SENSORS];
};

/*
 * sysctl kern.hakios.motion_ring: the last HAKIOS_MOTION_RING samples of each sensor, every one (the latest alone loses
 * those that come between two reads: a fusion of the gyroscope's and the accelerometer's wants them all, each at its
 * own time). Sample number c of sensor s is in sample[s][c % HAKIOS_MOTION_RING] while count[s] - c < HAKIOS_MOTION_RING.
 */
#define HAKIOS_MOTION_RING      32
struct hakios_motion_ring {
	uint32_t version;               /* HAKIOS_MOTION_VERSION */
	uint32_t count[HAKIOS_MOTION_SENSORS];
	struct {
		uint64_t time;          /* mach_absolute_time() when it was taken (accel, gyro, mag), or when the kernel had it */
		uint32_t v[3];
		int32_t accuracy;
	} sample[HAKIOS_MOTION_SENSORS][HAKIOS_MOTION_RING];
};

#ifdef KERNEL
struct hakios_qrtr_ops;
struct hakios_fastrpc_ops {
	bool (*open)(void);
	int (*send)(const void *message, uint32_t length);
	uint32_t stream;                /* apps SMMU stream id (ADSP: 0x1803, SLPI: 0x541) */
	uint64_t stream_bits;           /* (stream & 0xf) << 32 */
	uint64_t iova_base;             /* FastRPC SMMU address pool base (ADSP: 0x40000000, SLPI: 0x80000000) */
	const char *lib_path;           /* search path for bare filenames (ADSP: "/usr/lib/qcom/adsp/", SLPI: "/usr/lib/qcom/slpi/") */
};
/* The audio DSP or SLPI is up and linked: the sensors are asked for over its router. */
void hakios_ssc_dsp_up(const struct hakios_qrtr_ops *transport);
void hakios_ssc_dsp_up_ex(const struct hakios_qrtr_ops *transport, bool from_slpi);
/* Before the DSP goes: the streams stopped and the port given back. */
void hakios_ssc_dsp_down(void);
/* Screen off/on: pause everything except steps and raise to wake when off. */
void hakios_ssc_display(bool on);
/* A camera's frames come, or no more: the gyroscope streams with them. */
void hakios_ssc_camera(bool on);
/* The sensors' domain served its files over FastRPC (board/fastrpc.c). */
void hakios_fastrpc_dsp_up(void);
void hakios_fastrpc_dsp_up_ops(const struct hakios_fastrpc_ops *ops, bool from_slpi);
void hakios_fastrpc_dsp_down(void);
void hakios_fastrpc_input(const uint8_t *data, uint32_t length);        /* a message on its channel (the link's thread) */
/* Its channel, "fastrpcglink-apps-dsp" (board/adsp.c). */
bool hakios_adsp_fastrpc_open(void);
int hakios_adsp_fastrpc_send(const void *message, uint32_t length);
#endif

#endif /* _SYS_HAKIOS_MOTION_H_ */
