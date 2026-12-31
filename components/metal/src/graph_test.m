/*
 * graph_test: small graphs of Metal Performance Shaders Graph on the phone's GPU, each held against the same numbers
 * computed here on the processor. What Core ML on the GPU and every app with an MPSGraph stand on: MPSGraph asks for the
 * MPSNDArray kernels, specialised by function constants and linked with functions stitched for the graph.
 *
 *   graph_test [NAME...]     every graph, or the named ones
 *
 * A line for each: GRAPH name PASS|FAIL (the greatest difference), and at the end GRAPHS n graphs, n passed.
 *
 * SPDX-License-Identifier: MIT
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>
#import <IOSurface/IOSurfaceRef.h>
#import <objc/message.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static id<MTLDevice> gDevice;
static id<MTLCommandQueue> gQueue;

/* numbers that are the same in every run, between -1 and 1 */
static void
fill(float *v, size_t n, uint32_t seed)
{
	uint32_t x = seed * 2654435761u + 1;

	for (size_t i = 0; i < n; i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		v[i] = (float)(int32_t)x / 2147483648.0f;
	}
}

static size_t
count_of(NSArray<NSNumber *> *shape)
{
	size_t n = 1;

	for (NSNumber *d in shape) {
		n *= d.unsignedIntegerValue;
	}
	return n;
}

static MPSGraphTensorData *
data_of(const float *v, NSArray<NSNumber *> *shape)
{
	return [[MPSGraphTensorData alloc] initWithDevice:[MPSGraphDevice deviceWithMTLDevice:gDevice]
						     data:[NSData dataWithBytes:v length:count_of(shape) * sizeof(float)]
						    shape:shape
						 dataType:MPSDataTypeFloat32];
}

/* OUT of GRAPH given FEEDS, against WANT: the greatest difference, or infinity when the graph gave nothing */
static double
run(MPSGraph *graph, NSDictionary<MPSGraphTensor *, MPSGraphTensorData *> *feeds, MPSGraphTensor *out, const float *want, size_t n)
{
	NSDictionary<MPSGraphTensor *, MPSGraphTensorData *> *got = [graph runWithMTLCommandQueue:gQueue
											       feeds:feeds
										       targetTensors:@[ out ]
										    targetOperations:nil];
	MPSNDArray *array = [got[out] mpsndarray];
	double most = 0;

	if (array == nil || count_of(got[out].shape) != n) {
		return INFINITY;
	}
	float *have = calloc(n, sizeof(float));
	[array readBytes:have strideBytes:nil];
	for (size_t i = 0; i < n; i++) {
		const double d = fabs((double)have[i] - (double)want[i]);

		if (!(d <= most)) {
			most = isnan(d) ? INFINITY : d;
		}
	}
	free(have);
	return most;
}

/* --- the graphs --- */

static double
add(void)
{
	enum { N = 5 * 7 };
	float a[N], b[N], want[N];
	MPSGraph *g = [MPSGraph new];
	NSArray *shape = @[ @5, @7 ];

	fill(a, N, 1);
	fill(b, N, 2);
	for (int i = 0; i < N; i++) {
		want[i] = a[i] + b[i];
	}
	MPSGraphTensor *ta = [g placeholderWithShape:shape dataType:MPSDataTypeFloat32 name:nil];
	MPSGraphTensor *tb = [g placeholderWithShape:shape dataType:MPSDataTypeFloat32 name:nil];
	return run(g, @{ ta : data_of(a, shape), tb : data_of(b, shape) }, [g additionWithPrimaryTensor:ta secondaryTensor:tb name:nil], want, N);
}

static double
matmul_of(int rows, int inner, int cols)
{
	const size_t na = (size_t)rows * inner, nb = (size_t)inner * cols, nw = (size_t)rows * cols;
	float *a = malloc(na * 4), *b = malloc(nb * 4), *want = malloc(nw * 4);
	MPSGraph *g = [MPSGraph new];
	NSArray *sa = @[ @(rows), @(inner) ], *sb = @[ @(inner), @(cols) ];

	fill(a, na, 3);
	fill(b, nb, 4);
	for (int r = 0; r < rows; r++) {
		for (int c = 0; c < cols; c++) {
			double sum = 0;

			for (int k = 0; k < inner; k++) {
				sum += (double)a[r * inner + k] * b[k * cols + c];
			}
			want[r * cols + c] = (float)sum;
		}
	}
	MPSGraphTensor *ta = [g placeholderWithShape:sa dataType:MPSDataTypeFloat32 name:nil];
	MPSGraphTensor *tb = [g placeholderWithShape:sb dataType:MPSDataTypeFloat32 name:nil];
	const double most = run(g, @{ ta : data_of(a, sa), tb : data_of(b, sb) },
				[g matrixMultiplicationWithPrimaryTensor:ta secondaryTensor:tb name:nil], want, nw);
	free(a);
	free(b);
	free(want);
	return most;
}

static double
matmul(void)
{
	return matmul_of(17, 23, 19);
}

static double
matmul_large(void)
{
	return matmul_of(96, 128, 80);
}

/* channels first; OUT is outs x (h - k + 1 + 2 pad) x (w - k + 1 + 2 pad) */
static void
convolve(const float *in, int channels, int h, int w, const float *weights, int outs, int k, int pad, float *out)
{
	const int oh = h - k + 1 + 2 * pad, ow = w - k + 1 + 2 * pad;

	for (int o = 0; o < outs; o++) {
		for (int y = 0; y < oh; y++) {
			for (int x = 0; x < ow; x++) {
				double sum = 0;

				for (int c = 0; c < channels; c++) {
					for (int j = 0; j < k; j++) {
						for (int i = 0; i < k; i++) {
							const int sy = y + j - pad, sx = x + i - pad;

							if (sy >= 0 && sy < h && sx >= 0 && sx < w) {
								sum += (double)in[(c * h + sy) * w + sx] * weights[((o * channels + c) * k + j) * k + i];
							}
						}
					}
				}
				out[(o * oh + y) * ow + x] = (float)sum;
			}
		}
	}
}

static MPSGraphConvolution2DOpDescriptor *
conv_descriptor(int pad)
{
	return [MPSGraphConvolution2DOpDescriptor descriptorWithStrideInX:1 strideInY:1 dilationRateInX:1 dilationRateInY:1 groups:1
							      paddingLeft:pad paddingRight:pad paddingTop:pad paddingBottom:pad
							     paddingStyle:MPSGraphPaddingStyleExplicit
							       dataLayout:MPSGraphTensorNamedDataLayoutNCHW
							    weightsLayout:MPSGraphTensorNamedDataLayoutOIHW];
}

static double
conv(void)
{
	enum { C = 3, H = 12, W = 11, O = 4, K = 3 };
	static float in[C * H * W], weights[O * C * K * K], want[O * H * W];
	MPSGraph *g = [MPSGraph new];
	NSArray *si = @[ @1, @(C), @(H), @(W) ], *sw = @[ @(O), @(C), @(K), @(K) ];

	fill(in, C * H * W, 5);
	fill(weights, O * C * K * K, 6);
	convolve(in, C, H, W, weights, O, K, 1, want);
	MPSGraphTensor *ti = [g placeholderWithShape:si dataType:MPSDataTypeFloat32 name:nil];
	MPSGraphTensor *tw = [g placeholderWithShape:sw dataType:MPSDataTypeFloat32 name:nil];
	return run(g, @{ ti : data_of(in, si), tw : data_of(weights, sw) },
		   [g convolution2DWithSourceTensor:ti weightsTensor:tw descriptor:conv_descriptor(1) name:nil], want, O * H * W);
}

static void
soft_max(const float *v, int rows, int n, float *out)
{
	for (int r = 0; r < rows; r++) {
		double sum = 0;

		for (int i = 0; i < n; i++) {
			sum += exp(v[r * n + i]);
		}
		for (int i = 0; i < n; i++) {
			out[r * n + i] = (float)(exp(v[r * n + i]) / sum);
		}
	}
}

static double
softmax(void)
{
	enum { R = 5, N = 37 };
	float v[R * N], want[R * N];
	MPSGraph *g = [MPSGraph new];
	NSArray *shape = @[ @(R), @(N) ];

	fill(v, R * N, 7);
	soft_max(v, R, N, want);
	MPSGraphTensor *t = [g placeholderWithShape:shape dataType:MPSDataTypeFloat32 name:nil];
	return run(g, @{ t : data_of(v, shape) }, [g softMaxWithTensor:t axis:1 name:nil], want, R * N);
}

static double
sum(void)
{
	enum { R = 6, N = 41 };
	float v[R * N], want[R];
	MPSGraph *g = [MPSGraph new];
	NSArray *shape = @[ @(R), @(N) ];

	fill(v, R * N, 8);
	for (int r = 0; r < R; r++) {
		double s = 0;

		for (int i = 0; i < N; i++) {
			s += v[r * N + i];
		}
		want[r] = (float)s;
	}
	MPSGraphTensor *t = [g placeholderWithShape:shape dataType:MPSDataTypeFloat32 name:nil];
	return run(g, @{ t : data_of(v, shape) }, [g reductionSumWithTensor:t axis:1 name:nil], want, R);
}

/* a small classifier: a convolution with a bias, relu, the largest of each 2x2, a matrix, softmax */
static double
net(void)
{
	enum { C = 3, H = 16, W = 16, O = 8, K = 3, CLASSES = 10, FLAT = O * (H / 2) * (W / 2) };
	static float in[C * H * W], weights[O * C * K * K], bias[O], full[FLAT * CLASSES], after[O * H * W], pooled[FLAT];
	float scores[CLASSES], want[CLASSES];
	MPSGraph *g = [MPSGraph new];
	NSArray *si = @[ @1, @(C), @(H), @(W) ];

	fill(in, C * H * W, 9);
	fill(weights, O * C * K * K, 10);
	fill(bias, O, 11);
	fill(full, FLAT * CLASSES, 12);
	convolve(in, C, H, W, weights, O, K, 1, after);
	for (int o = 0; o < O; o++) {
		for (int y = 0; y < H / 2; y++) {
			for (int x = 0; x < W / 2; x++) {
				float most = 0;   /* (relu's floor) */

				for (int i = 0; i < 4; i++) {
					most = fmaxf(most, after[(o * H + 2 * y + i / 2) * W + 2 * x + i % 2] + bias[o]);
				}
				pooled[(o * (H / 2) + y) * (W / 2) + x] = most;
			}
		}
	}
	for (int c = 0; c < CLASSES; c++) {
		double s = 0;

		for (int i = 0; i < FLAT; i++) {
			s += (double)pooled[i] * full[i * CLASSES + c];
		}
		scores[c] = (float)(s / 16);
	}
	soft_max(scores, 1, CLASSES, want);

	MPSGraphTensor *ti = [g placeholderWithShape:si dataType:MPSDataTypeFloat32 name:nil];
	MPSGraphTensor *(^held)(const float *, NSArray *) = ^(const float *v, NSArray *shape) {
		return [g constantWithData:[NSData dataWithBytes:v length:count_of(shape) * 4] shape:shape dataType:MPSDataTypeFloat32];
	};
	MPSGraphTensor *t = [g convolution2DWithSourceTensor:ti weightsTensor:held(weights, @[ @(O), @(C), @(K), @(K) ])
						  descriptor:conv_descriptor(1) name:nil];
	t = [g additionWithPrimaryTensor:t secondaryTensor:held(bias, @[ @1, @(O), @1, @1 ]) name:nil];
	t = [g reLUWithTensor:t name:nil];
	t = [g maxPooling2DWithSourceTensor:t
				 descriptor:[MPSGraphPooling2DOpDescriptor descriptorWithKernelWidth:2 kernelHeight:2 strideInX:2 strideInY:2
											 paddingStyle:MPSGraphPaddingStyleTF_VALID
											   dataLayout:MPSGraphTensorNamedDataLayoutNCHW]
				       name:nil];
	t = [g reshapeTensor:t withShape:@[ @1, @(FLAT) ] name:nil];
	t = [g matrixMultiplicationWithPrimaryTensor:t secondaryTensor:held(full, @[ @(FLAT), @(CLASSES) ]) name:nil];
	t = [g multiplicationWithPrimaryTensor:t secondaryTensor:[g constantWithScalar:1.0 / 16 dataType:MPSDataTypeFloat32] name:nil];
	t = [g softMaxWithTensor:t axis:1 name:nil];
	return run(g, @{ ti : data_of(in, si) }, t, want, CLASSES);
}

/* one graph of one float input of SHAPE (numbers between -1 and 1), what MAKE makes of it against WANT */
static double
one(NSArray<NSNumber *> *shape, uint32_t seed, MPSGraphTensor *(^make)(MPSGraph *g, MPSGraphTensor *t), size_t n,
    void (^expect)(const float *in, float *want))
{
	const size_t count = count_of(shape);
	float *in = malloc(count * 4), *want = calloc(n, 4);
	MPSGraph *g = [MPSGraph new];

	fill(in, count, seed);
	expect(in, want);
	MPSGraphTensor *t = [g placeholderWithShape:shape dataType:MPSDataTypeFloat32 name:nil];
	const double most = run(g, @{ t : data_of(in, shape) }, make(g, t), want, n);
	free(in);
	free(want);
	return most;
}

/* a matrix product in half precision, of a batch of three */
static double
matmul_half(void)
{
	enum { N = 3, R = 14, INNER = 32, C = 9 };
	return one(@[ @(N), @(R), @(INNER) ], 13, ^(MPSGraph *g, MPSGraphTensor *t) {
		MPSGraphTensor *h = [g castTensor:t toType:MPSDataTypeFloat16 name:@"h"];
		MPSGraphTensor *u = [g transposeTensor:[g sliceTensor:h dimension:1 start:0 length:C name:nil] dimension:1 withDimension:2 name:nil];
		return [g castTensor:[g matrixMultiplicationWithPrimaryTensor:h secondaryTensor:u name:nil] toType:MPSDataTypeFloat32 name:@"f"];
	}, N * R * C, ^(const float *in, float *want) {
		for (int n = 0; n < N; n++) {
			for (int r = 0; r < R; r++) {
				for (int c = 0; c < C; c++) {
					double s = 0;

					for (int i = 0; i < INNER; i++) {
						s += (double)in[(n * R + r) * INNER + i] * in[(n * R + c) * INNER + i];
					}
					want[(n * R + r) * C + c] = (float)s;
				}
			}
		}
	});
}

/* a choice by a comparison, whose truths are a tensor of their own; its answer read through the tensor data's surface */
static double
choose(void)
{
	enum { N = 4 * 33 };
	const double most = one(@[ @4, @33 ], 25, ^(MPSGraph *g, MPSGraphTensor *t) {
		MPSGraphTensor *half = [g constantWithScalar:0.25 dataType:MPSDataTypeFloat32];
		MPSGraphTensor *less = [g lessThanWithPrimaryTensor:t secondaryTensor:half name:nil];
		return [g selectWithPredicateTensor:less truePredicateTensor:[g divisionWithPrimaryTensor:t secondaryTensor:half name:nil]
				falsePredicateTensor:[g maximumWithPrimaryTensor:t secondaryTensor:half name:nil] name:nil];
	}, N, ^(const float *in, float *want) {
		for (int i = 0; i < N; i++) {
			want[i] = in[i] < 0.25f ? in[i] / 0.25f : fmaxf(in[i], 0.25f);
		}
	});

	/* (a buffer's bytes as a surface, as MPSGraph asks for them) */
	id<MTLBuffer> b = [gDevice newBufferWithLength:40000 options:0];
	SEL around = sel_getUid("_aneIOSurface");

	for (int i = 0; i < 10000; i++) {
		((float *)b.contents)[i] = (float)i;
	}
	const IOSurfaceRef shared = [(id)b respondsToSelector:around] ? ((IOSurfaceRef(*)(id, SEL))objc_msgSend)(b, around) : NULL;
	if (shared == NULL || IOSurfaceGetAllocSize(shared) < 40000 || ((const float *)IOSurfaceGetBaseAddress(shared))[9999] != 9999) {
		printf("  a buffer's surface: %s\n", shared == NULL ? "none" : "not its bytes");
		return INFINITY;
	}
	return most;
}

/* the functions of one number, which a graph's stitched functions are made of */
static double
functions(void)
{
	enum { N = 8 * 33 };
	return one(@[ @8, @33 ], 15, ^(MPSGraph *g, MPSGraphTensor *t) {
		MPSGraphTensor *v = [g additionWithPrimaryTensor:[g tanhWithTensor:t name:nil] secondaryTensor:[g exponentWithTensor:t name:nil] name:nil];
		v = [g additionWithPrimaryTensor:v secondaryTensor:[g erfWithTensor:t name:nil] name:nil];
		v = [g additionWithPrimaryTensor:v secondaryTensor:[g asinhWithTensor:t name:nil] name:nil];
		v = [g additionWithPrimaryTensor:v secondaryTensor:[g sigmoidWithTensor:t name:nil] name:nil];
		return [g additionWithPrimaryTensor:v secondaryTensor:[g squareRootWithTensor:[g absoluteWithTensor:t name:nil] name:nil] name:nil];
	}, N, ^(const float *in, float *want) {
		for (int i = 0; i < N; i++) {
			const double x = in[i];

			want[i] = (float)(tanh(x) + exp(x) + erf(x) + asinh(x) + 1 / (1 + exp(-x)) + sqrt(fabs(x)));
		}
	});
}

/* the mean and variance along the last axis, and each number put right by them */
static double
layer_norm(void)
{
	enum { R = 7, N = 48 };
	return one(@[ @(R), @(N) ], 16, ^(MPSGraph *g, MPSGraphTensor *t) {
		MPSGraphTensor *mean = [g meanOfTensor:t axes:@[ @1 ] name:nil], *var = [g varianceOfTensor:t axes:@[ @1 ] name:nil];
		return [g normalizationWithTensor:t meanTensor:mean varianceTensor:var gammaTensor:nil betaTensor:nil epsilon:1e-5f name:nil];
	}, R * N, ^(const float *in, float *want) {
		for (int r = 0; r < R; r++) {
			double mean = 0, var = 0;

			for (int i = 0; i < N; i++) {
				mean += in[r * N + i] / (double)N;
			}
			for (int i = 0; i < N; i++) {
				var += (in[r * N + i] - mean) * (in[r * N + i] - mean) / N;
			}
			for (int i = 0; i < N; i++) {
				want[r * N + i] = (float)((in[r * N + i] - mean) / sqrt(var + 1e-5));
			}
		}
	});
}

static double
transpose(void)
{
	enum { A = 5, B = 12, C = 9 };
	return one(@[ @(A), @(B), @(C) ], 17, ^(MPSGraph *g, MPSGraphTensor *t) {
		return [g transposeTensor:t dimension:0 withDimension:2 name:nil];
	}, A * B * C, ^(const float *in, float *want) {
		for (int a = 0; a < A; a++) {
			for (int b = 0; b < B; b++) {
				for (int c = 0; c < C; c++) {
					want[(c * B + b) * A + a] = in[(a * B + b) * C + c];
				}
			}
		}
	});
}

/* rows picked by a table of numbers */
static double
gather(void)
{
	enum { R = 11, N = 13, P = 6 };
	static const int32_t picks[P] = { 10, 0, 3, 3, 7, 1 };
	return one(@[ @(R), @(N) ], 18, ^(MPSGraph *g, MPSGraphTensor *t) {
		MPSGraphTensor *at = [g constantWithData:[NSData dataWithBytes:picks length:sizeof(picks)] shape:@[ @(P) ] dataType:MPSDataTypeInt32];
		return [g gatherWithUpdatesTensor:t indicesTensor:at axis:0 batchDimensions:0 name:nil];
	}, P * N, ^(const float *in, float *want) {
		for (int p = 0; p < P; p++) {
			memcpy(want + p * N, in + picks[p] * N, N * 4);
		}
	});
}

static int
ascending(const void *a, const void *b)
{
	const float x = *(const float *)a, y = *(const float *)b;

	return x < y ? -1 : x > y;
}

static double
sort(void)
{
	enum { R = 3, N = 300 };
	return one(@[ @(R), @(N) ], 19, ^(MPSGraph *g, MPSGraphTensor *t) {
		return [g sortWithTensor:t axis:1 name:nil];
	}, R * N, ^(const float *in, float *want) {
		memcpy(want, in, R * N * 4);
		for (int r = 0; r < R; r++) {
			qsort(want + r * N, N, 4, ascending);
		}
	});
}

/* the largest and the mean over two axes at once, and a running sum */
static double
reductions(void)
{
	enum { A = 6, B = 10, C = 14 };
	return one(@[ @(A), @(B), @(C) ], 20, ^(MPSGraph *g, MPSGraphTensor *t) {
		MPSGraphTensor *top = [g reductionMaximumWithTensor:t axes:@[ @1, @2 ] name:nil];
		MPSGraphTensor *mean = [g meanOfTensor:t axes:@[ @1, @2 ] name:nil];
		return [g cumulativeSumWithTensor:[g additionWithPrimaryTensor:top secondaryTensor:mean name:nil] axis:0 name:nil];
	}, A, ^(const float *in, float *want) {
		double sum = 0;

		for (int a = 0; a < A; a++) {
			double top = -INFINITY, mean = 0;

			for (int i = 0; i < B * C; i++) {
				top = fmax(top, in[a * B * C + i]);
				mean += in[a * B * C + i] / (double)(B * C);
			}
			sum += top + mean;
			want[a] = (float)sum;
		}
	});
}

/* a filter a channel, and a convolution of many channels */
static double
conv_depthwise(void)
{
	enum { C = 8, H = 20, W = 18, K = 3 };
	static float weights[C * K * K];

	fill(weights, C * K * K, 21);
	return one(@[ @1, @(C), @(H), @(W) ], 22, ^(MPSGraph *g, MPSGraphTensor *t) {
		MPSGraphConvolution2DOpDescriptor *d = conv_descriptor(1);

		d.groups = C;
		return [g convolution2DWithSourceTensor:t
					  weightsTensor:[g constantWithData:[NSData dataWithBytes:weights length:sizeof(weights)]
								      shape:@[ @(C), @1, @(K), @(K) ] dataType:MPSDataTypeFloat32]
					     descriptor:d name:nil];
	}, C * H * W, ^(const float *in, float *want) {
		for (int c = 0; c < C; c++) {
			convolve(in + c * H * W, 1, H, W, weights + c * K * K, 1, K, 1, want + c * H * W);
		}
	});
}

static double
conv_wide(void)
{
	enum { C = 32, H = 40, W = 36, O = 24, K = 3 };
	static float weights[O * C * K * K];

	fill(weights, O * C * K * K, 23);
	return one(@[ @1, @(C), @(H), @(W) ], 24, ^(MPSGraph *g, MPSGraphTensor *t) {
		return [g convolution2DWithSourceTensor:t
					  weightsTensor:[g constantWithData:[NSData dataWithBytes:weights length:sizeof(weights)]
								      shape:@[ @(O), @(C), @(K), @(K) ] dataType:MPSDataTypeFloat32]
					     descriptor:conv_descriptor(1) name:nil];
	}, O * H * W, ^(const float *in, float *want) {
		convolve(in, C, H, W, weights, O, K, 1, want);
	});
}

static const struct {
	const char *name;
	double (*run)(void);
	double may;   /* the greatest difference that is still the same number, rounded another way */
} graphs[] = {
	{ "add", add, 1e-6 },
	{ "matmul", matmul, 1e-5 },
	{ "matmul_large", matmul_large, 5e-5 },
	{ "conv", conv, 1e-5 },
	{ "softmax", softmax, 1e-6 },
	{ "sum", sum, 1e-5 },
	{ "matmul_half", matmul_half, 3e-2 },
	{ "choose", choose, 1e-6 },
	{ "functions", functions, 5e-6 },
	{ "layer_norm", layer_norm, 1e-5 },
	{ "transpose", transpose, 0 },
	{ "gather", gather, 0 },
	{ "sort", sort, 0 },
	{ "reductions", reductions, 1e-5 },
	{ "conv_depthwise", conv_depthwise, 1e-5 },
	{ "conv_wide", conv_wide, 1e-4 },
	{ "net", net, 1e-4 },
};

int
main(int argc, char **argv)
{
	unsigned ran = 0, passed = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	@autoreleasepool {
		gDevice = MTLCreateSystemDefaultDevice();
		gQueue = [gDevice newCommandQueue];
		if (gQueue == nil) {
			printf("GRAPHS no Metal device\n");
			return 1;
		}
		for (size_t i = 0; i < sizeof(graphs) / sizeof(graphs[0]); i++) {
			bool wanted = argc < 2;

			for (int k = 1; k < argc; k++) {
				wanted |= strcmp(argv[k], graphs[i].name) == 0;
			}
			if (!wanted) {
				continue;
			}
			ran++;
			@autoreleasepool {
				@try {
					const NSTimeInterval began = NSProcessInfo.processInfo.systemUptime;
					const double most = graphs[i].run();
					const bool ok = most <= graphs[i].may;

					passed += ok;
					printf("GRAPH %s %s (%g at most apart, %g allowed; %.0f ms)\n", graphs[i].name, ok ? "PASS" : "FAIL", most,
					       graphs[i].may, 1e3 * (NSProcessInfo.processInfo.systemUptime - began));
				} @catch (NSException *e) {
					printf("GRAPH %s FAIL (%s)\n", graphs[i].name, e.reason.UTF8String);
				}
			}
		}
	}
	printf("GRAPHS %u graphs, %u passed\n", ran, passed);
	return ran == passed && ran != 0 ? 0 : 1;
}
