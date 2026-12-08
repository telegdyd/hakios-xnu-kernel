/*
 * camera_avtest: what cameras Darwin lists for applications, as AVFoundation gives them: the video
 * devices, every format of the default one (on this machine the device is libhakios-media.dylib's
 * in mediaserverd: camera_device.c, the kernel's /dev/hakios-camera, cam=5), and its flash: whether it
 * has one, and the flash modes a photo output offers with it (what Camera.app's flash button shows).
 *
 * usage: camera_avtest
 *
 * Frames are for applications in the foreground, as Darwin has it: a program like this one is not
 * given any (its session is interrupted at once). Camera.app is the test for those (rc.jobs.camera).
 */
#import <AVFoundation/AVFoundation.h>
#include <stdio.h>

int
main(void)
{
	@autoreleasepool {
		setvbuf(stdout, NULL, _IOLBF, 0);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
		NSArray *devices = [AVCaptureDevice devicesWithMediaType:AVMediaTypeVideo];
#pragma clang diagnostic pop
		printf("camera_avtest: %lu video device(s)\n", (unsigned long)devices.count);
		for (AVCaptureDevice *d in devices) {
			printf("camera_avtest:   %s (%s), position %ld, %lu formats\n", d.localizedName.UTF8String, d.uniqueID.UTF8String,
			    (long)d.position, (unsigned long)d.formats.count);
		}
		AVCaptureDevice *device = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
		if (device == nil) {
			printf("camera_avtest: no default video device\n");
			return 1;
		}
		for (AVCaptureDeviceFormat *f in device.formats) {
			printf("camera_avtest:   format %s\n", f.description.UTF8String);
		}
		printf("camera_avtest: the default device's active format: %s\n", device.activeFormat.description.UTF8String);

		/* the flash, as Camera.app asks for it: the device's, and the modes a photo output offers with it */
		printf("camera_avtest: flash: hasFlash %d, flashAvailable %d, hasTorch %d, torchAvailable %d\n", device.hasFlash,
		    device.isFlashAvailable, device.hasTorch, device.isTorchAvailable);
		NSError *error = nil;
		AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:device error:&error];
		AVCaptureSession *session = [AVCaptureSession new];
		AVCapturePhotoOutput *photo = [AVCapturePhotoOutput new];
		if (input == nil || ![session canAddInput:input] || ![session canAddOutput:photo]) {
			printf("camera_avtest: flash: no photo output (%s)\n", error.description.UTF8String ?: "the session refused it");
			return 0;
		}
		[session addInput:input];
		[session addOutput:photo];
		printf("camera_avtest: flash: the photo output's modes:");
		for (NSNumber *mode in photo.supportedFlashModes) {
			printf(" %s", mode.integerValue == AVCaptureFlashModeOff ? "off" : mode.integerValue == AVCaptureFlashModeOn ? "on" :
			    mode.integerValue == AVCaptureFlashModeAuto ? "auto" : "?");
		}
		printf("\n");
		return 0;
	}
}
