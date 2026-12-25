/* Portrait's blur given a scaler (camera_scaler.c) */
#ifndef CAMERA_SCALER_H
#define CAMERA_SCALER_H

/* called as images are loaded: the scaler is there once AppleCVAPhoto is */
void hakios_camera_scaler(void);

/* camera_device.c: a line for the console */
void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

#endif
