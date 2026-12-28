/* An IOSurface's pixels for a driver written in C (drivers/iokit/MiniIOSurface.cpp). */
#ifndef _SYS_HAKIOS_SURFACE_VIEW_H_
#define _SYS_HAKIOS_SURFACE_VIEW_H_

#include <stdbool.h>
#include <stdint.h>

struct hakios_surface_view {
	uint32_t width, height, format;
	uint32_t planes;                /* described below, at most two */
	struct {
		const uint8_t *at;      /* wired and mapped in the kernel for as long as the surface is held */
		uint32_t stride, rows;  /* whole rows of it lie in the surface */
	} plane[2];
};
_Static_assert(sizeof(struct hakios_surface_view) == 48, "MiniIOSurface.cpp declares it again");

/* The surface of that ID, held until hakios_surface_drop(); NULL when there is none or its planes are not in its memory. */
void *hakios_surface_hold(uint32_t sid, struct hakios_surface_view *view);
void hakios_surface_drop(void *surface);
/* Whether that hold is the last: everybody else has let the surface go. */
bool hakios_surface_alone(void *surface);
/* The bytes of its memory from AT, in one of its planes, on. */
uint64_t hakios_surface_room(void *surface, const uint8_t *at);
/*
 * A device that writes a held surface's memory itself, past the processors' caches (the video decoder): before it is given
 * the surface, so that nothing a processor wrote is put back over what it writes; and once it has written: the surface has
 * changed for all who look at its seed, and the next processor to lock it reads what is in memory.
 */
void hakios_surface_device_takes(void *surface);
void hakios_surface_device_wrote(void *surface);

#endif
