/*
 * movie_test: several movies read at once, or one written again as HEVC, as a program does it with AVFoundation.
 *
 * usage: movie_test read FILE...         each file by a thread of its own, all at once: the frames, their rate, and a sum
 *                                        of their pixels, the same whether a file is read alone or beside others
 *        movie_test write FROM TO        FROM's pictures written to TO as HEVC (AVAssetWriter: mediaplaybackd)
 */
#import <AVFoundation/AVFoundation.h>
#include <stdio.h>
#include <string.h>

static AVAssetReaderTrackOutput *
pictures(NSString *path, AVAssetReader **reader, AVAssetTrack **track)
{
	AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:path] options:nil];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	*track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
#pragma clang diagnostic pop
	NSError *error = nil;

	*reader = [AVAssetReader assetReaderWithAsset:asset error:&error];
	if (*track == nil || *reader == nil) {
		printf("movie_test: %s: not a movie (%s)\n", path.UTF8String, error.description.UTF8String ?: "no pictures");
		return nil;
	}
	AVAssetReaderTrackOutput *out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:*track
	    outputSettings:@{ (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) }];
	[*reader addOutput:out];
	return [*reader startReading] ? out : nil;
}

static uint64_t
sum_of(CVPixelBufferRef pixels, uint64_t sum)
{
	if (CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return 0;
	}
	for (size_t plane = 0; plane < CVPixelBufferGetPlaneCount(pixels); plane++) {
		const uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(pixels, plane);
		const size_t row = CVPixelBufferGetBytesPerRowOfPlane(pixels, plane);
		const size_t width = CVPixelBufferGetWidthOfPlane(pixels, plane) * (plane ? 2 : 1);

		for (size_t y = 0; y < CVPixelBufferGetHeightOfPlane(pixels, plane); y += 7) {
			for (size_t x = 0; x < width; x += 13) {
				sum = (sum ^ base[y * row + x]) * 1099511628211ull;
			}
		}
	}
	CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
	return sum;
}

static void
read_one(NSString *path, int number)
{
	@autoreleasepool {
		AVAssetReader *reader;
		AVAssetTrack *track;
		AVAssetReaderTrackOutput *out = pictures(path, &reader, &track);
		uint64_t sum = 14695981039346656037ull;
		unsigned frames = 0;
		CFAbsoluteTime began = CFAbsoluteTimeGetCurrent();

		for (CMSampleBufferRef s; out != nil && (s = [out copyNextSampleBuffer]) != NULL; CFRelease(s)) {
			CVPixelBufferRef pixels = CMSampleBufferGetImageBuffer(s);

			if (pixels != NULL) {
				sum = sum_of(pixels, sum);
				frames++;
			}
		}
		double took = CFAbsoluteTimeGetCurrent() - began;
		printf("movie_test: %d %s: %u frames in %.2f s (%.0f a second), sum %016llx, %s %s\n", number,
		    path.lastPathComponent.UTF8String, frames, took, frames / took, sum,
		    reader.status == AVAssetReaderStatusCompleted ? "whole" : "NOT whole", reader.error.description.UTF8String ?: "");
	}
}

static int
write_again(NSString *from, NSString *to)
{
	AVAssetReader *reader;
	AVAssetTrack *track;
	AVAssetReaderTrackOutput *out = pictures(from, &reader, &track);
	NSError *error = nil;

	if (out == nil) {
		return 1;
	}
	CGSize size = track.naturalSize;
	AVAssetWriter *writer = [AVAssetWriter assetWriterWithURL:[NSURL fileURLWithPath:to] fileType:AVFileTypeQuickTimeMovie error:&error];
	AVAssetWriterInput *in = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:@{
		AVVideoCodecKey: AVVideoCodecTypeHEVC, AVVideoWidthKey: @(size.width), AVVideoHeightKey: @(size.height),
		AVVideoCompressionPropertiesKey: @{ AVVideoAverageBitRateKey: @8000000, AVVideoExpectedSourceFrameRateKey: @30 },
	}];
	[writer addInput:in];
	if (![writer startWriting]) {
		printf("movie_test: not begun: %s\n", writer.error.description.UTF8String);
		return 1;
	}
	CFAbsoluteTime began = CFAbsoluteTimeGetCurrent();
	unsigned frames = 0;
	[writer startSessionAtSourceTime:kCMTimeZero];
	for (CMSampleBufferRef s; writer.status == AVAssetWriterStatusWriting && (s = [out copyNextSampleBuffer]) != NULL; CFRelease(s)) {
		while (!in.readyForMoreMediaData && writer.status == AVAssetWriterStatusWriting) {
			usleep(2000);
		}
		frames += [in appendSampleBuffer:s];
	}
	[in markAsFinished];
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	[writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
	dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC));
	double took = CFAbsoluteTimeGetCurrent() - began;
	printf("movie_test: %u frames of %.0fx%.0f written in %.2f s (%.0f a second): %s %s\n", frames, size.width, size.height, took,
	    frames / took, writer.status == AVAssetWriterStatusCompleted ? "whole" : "NOT whole", writer.error.description.UTF8String ?: "");
	return writer.status != AVAssetWriterStatusCompleted;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		setvbuf(stdout, NULL, _IOLBF, 0);
		if (argc == 4 && strcmp(argv[1], "write") == 0) {
			return write_again(@(argv[2]), @(argv[3]));
		}
		if (argc < 3 || strcmp(argv[1], "read") != 0) {
			printf("usage: movie_test read FILE... | write FROM TO\n");
			return 2;
		}
		dispatch_group_t all = dispatch_group_create();
		for (int i = 2; i < argc; i++) {
			NSString *path = @(argv[i]);

			dispatch_group_async(all, dispatch_queue_create("movie", NULL), ^{ read_one(path, i - 1); });
		}
		dispatch_group_wait(all, DISPATCH_TIME_FOREVER);
	}
	return 0;
}
