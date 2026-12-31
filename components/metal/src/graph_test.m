/*
 * graph_test: small graphs of Metal Performance Shaders Graph on the phone's GPU, each held against the same numbers
 * computed here on the processor. What Core ML on the GPU and every app with an MPSGraph stand on: MPSGraph asks for the
 * MPSNDArray kernels, specialised by function constants and linked with functions stitched for the graph. And two kernels
 * of our own, for what such kernels ask of the driver's compiler: narrow numbers in buffers, and arrays of a thread's own.
 * And memory of the program's own as a buffer (newBufferWithBytesNoCopy), which the GPU reads through the processors' caches.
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
#include <sys/mman.h>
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

/* half precision, as the networks of apps have it: K by K filters, the weights made half here */
static double
conv_half_of(int k)
{
	enum { C = 32, H = 40, W = 36, O = 24 };
	const size_t n = (size_t)O * C * k * k;
	float *weights = malloc(n * 4);
	__fp16 *half = malloc(n * 2);

	fill(weights, n, 27);
	for (size_t i = 0; i < n; i++) {
		weights[i] = half[i] = weights[i];
	}
	const double most = one(@[ @1, @(C), @(H), @(W) ], 28, ^(MPSGraph *g, MPSGraphTensor *t) {
		MPSGraphTensor *w = [g constantWithData:[NSData dataWithBytes:half length:n * 2] shape:@[ @(O), @(C), @(k), @(k) ] dataType:MPSDataTypeFloat16];
		MPSGraphTensor *h = [g convolution2DWithSourceTensor:[g castTensor:t toType:MPSDataTypeFloat16 name:@"h"] weightsTensor:w
							  descriptor:conv_descriptor(k / 2) name:nil];
		return [g castTensor:h toType:MPSDataTypeFloat32 name:@"f"];
	}, (size_t)O * H * W, ^(const float *in, float *want) {
		convolve(in, C, H, W, weights, O, k, k / 2, want);
	});
	free(weights);
	free(half);
	return most;
}

static double
conv_half(void)
{
	return fmax(conv_half_of(3), conv_half_of(1));
}

/*
 * How long the GPU takes for a multiply-add of a network's convolution, in picoseconds: the best of a few rounds of four of
 * 64 channels each. 360 when the kernel had its weights in private memory and read past the texture cache; 17 after, at the
 * GPU's middle speed. A network of Geekbench's took minutes for what takes seconds.
 */
static double
conv_speed(void)
{
	enum { CH = 64, SIZE = 128, K = 3, LAYERS = 4, ROUNDS = 8 };
	MPSGraph *g = [MPSGraph new];
	NSArray *shape = @[ @1, @(CH), @(SIZE), @(SIZE) ];
	NSMutableData *weights = [NSMutableData dataWithLength:CH * CH * K * K * 2], *in = [NSMutableData dataWithLength:CH * SIZE * SIZE * 2];
	MPSGraphTensor *t0 = [g placeholderWithShape:shape dataType:MPSDataTypeFloat16 name:nil], *t = t0;
	double best = INFINITY;

	for (int i = 0; i < CH * CH * K * K; i++) {
		((__fp16 *)weights.mutableBytes)[i] = (i % 7 - 3) / 512.0f;
	}
	for (int i = 0; i < LAYERS; i++) {
		t = [g convolution2DWithSourceTensor:t
				       weightsTensor:[g constantWithData:weights shape:@[ @(CH), @(CH), @(K), @(K) ] dataType:MPSDataTypeFloat16]
					  descriptor:conv_descriptor(1) name:nil];
	}
	MPSGraphTensorData *data = [[MPSGraphTensorData alloc] initWithDevice:[MPSGraphDevice deviceWithMTLDevice:gDevice] data:in shape:shape
								     dataType:MPSDataTypeFloat16];
	for (int i = 0; i < ROUNDS; i++) {
		@autoreleasepool {
			const NSTimeInterval began = NSProcessInfo.processInfo.systemUptime;

			if ([g runWithMTLCommandQueue:gQueue feeds:@{ t0 : data } targetTensors:@[ t ] targetOperations:nil][t] == nil) {
				return INFINITY;
			}
			best = fmin(best, NSProcessInfo.processInfo.systemUptime - began);
		}
	}
	return best * 1e12 / ((double)CH * CH * K * K * SIZE * SIZE * LAYERS);
}

/*
 * What MPSGraph keeps its passing arrays in: a placement heap, whose resources lie at the offsets they are put at and
 * share its bytes where those overlap. The number of bytes that are wrong.
 */
static double
heap_shared(void)
{
	enum { K = 1024 };
	MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
	__block double wrong = 0;

	hd.type = MTLHeapTypePlacement;
	hd.storageMode = MTLStorageModeShared;
	hd.hazardTrackingMode = MTLHazardTrackingModeTracked;
	hd.size = 1024 * K;
	id<MTLHeap> heap = [gDevice newHeapWithDescriptor:hd];
	id<MTLBuffer> a = [heap newBufferWithLength:64 * K options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeTracked offset:0];
	id<MTLBuffer> b = [heap newBufferWithLength:64 * K options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeTracked offset:32 * K];
	id<MTLBuffer> after = [heap newBufferWithLength:64 * K options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeTracked offset:512 * K];
	id<MTLBuffer> back = [gDevice newBufferWithLength:64 * K options:MTLResourceStorageModeShared];
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:64 height:64 mipmapped:NO];

	td.storageMode = MTLStorageModeShared;
	td.hazardTrackingMode = MTLHazardTrackingModeTracked;
	td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
	const MTLSizeAndAlign needs = [gDevice heapTextureSizeAndAlignWithDescriptor:td];
	const NSUInteger at = (256 * K + needs.align - 1) / needs.align * needs.align;
	id<MTLTexture> t = [heap newTextureWithDescriptor:td offset:at];

	if (a == nil || b == nil || after == nil || back == nil || t == nil || at + needs.size > 512 * K) {
		return INFINITY;
	}
	if (a.heap != heap || b.heap != heap || t.heap != heap || b.heapOffset != 32 * K || t.heapOffset != at) {
		printf("GRAPH heap_shared: a resource does not say where in its heap it lies\n");
		return INFINITY;
	}
	if (b.gpuAddress != a.gpuAddress + 32 * K || (char *)b.contents != (char *)a.contents + 32 * K) {
		printf("GRAPH heap_shared: two overlapping buffers do not share their bytes\n");
		return INFINITY;
	}
	id<MTLCommandBuffer> c = [gQueue commandBuffer];
	id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];

	/* (written one over the other, and the last one stands) */
	[e fillBuffer:after range:NSMakeRange(0, 64 * K) value:0x44];
	[e fillBuffer:b range:NSMakeRange(0, 64 * K) value:0x22];
	[e fillBuffer:a range:NSMakeRange(0, 64 * K) value:0x11];
	[e copyFromBuffer:b sourceOffset:0 toBuffer:back destinationOffset:0 size:64 * K];
	/* (a texture beside them: what goes in comes out, and nothing around it changes) */
	[e copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:16 * K sourceSize:MTLSizeMake(64, 64, 1)
		toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
	[e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 64, 1)
		  toBuffer:a destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16 * K];
	[e endEncoding];
	[c commit];
	[c waitUntilCompleted];
	void (^all)(id<MTLBuffer>, int, int, uint8_t) = ^(id<MTLBuffer> of, int from, int to, uint8_t want) {
		for (int i = from; i < to; i++) {
			wrong += ((const uint8_t *)of.contents)[i] != want;
		}
	};
	all(a, 0, 64 * K, 0x11);
	all(b, 0, 32 * K, 0x11);
	all(b, 32 * K, 64 * K, 0x22);
	all(back, 0, 32 * K, 0x11);
	all(back, 32 * K, 64 * K, 0x22);
	all(after, 0, 64 * K, 0x44);
	return c.status == MTLCommandBufferStatusCompleted ? wrong : INFINITY;
}

/*
 * ... and it costs its own size, however much is put into it and for however long its resources live: 24 heaps of 4 MB with
 * eight buffers of 2 MB over one another in each, as MPSGraph makes them for one run of a network after another. The MB
 * more than the heaps' own while everything lives, or what is left once all of it is gone.
 */
static double
heap_memory(void)
{
	enum { HEAPS = 24, BUFFERS = 8, M = 1024 * 1024 };
	const NSUInteger before = gDevice.currentAllocatedSize;
	NSUInteger full = 0;

	@autoreleasepool {
		NSMutableArray *live = [NSMutableArray array];
		MTLHeapDescriptor *hd = [MTLHeapDescriptor new];

		hd.type = MTLHeapTypePlacement;
		hd.storageMode = MTLStorageModeShared;
		hd.size = 4 * M;
		for (int i = 0; i < HEAPS; i++) {
			id<MTLHeap> heap = [gDevice newHeapWithDescriptor:hd];

			for (int k = 0; k < BUFFERS; k++) {
				id<MTLBuffer> b = [heap newBufferWithLength:2 * M options:MTLResourceStorageModeShared offset:(NSUInteger)k * M / 4];

				if (b == nil) {
					return INFINITY;
				}
				((uint8_t *)b.contents)[k] = 1;
				[live addObject:b];   /* (the heap itself lives by them) */
			}
		}
		full = gDevice.currentAllocatedSize;
	}
	const NSUInteger after = gDevice.currentAllocatedSize;
	const double more = ((double)full - (double)before) / M - 4 * HEAPS, left = ((double)after - (double)before) / M;

	return fmax(0, fmax(more, left));
}

/*
 * What a program that runs everything in one autorelease pool keeps: heaps whose textures are all gone, as MPS leaves them
 * with each finished command buffer. 45 of 100 MB are more than an app has room for at once (4 GB of addresses), so each new
 * one is made of what the ones before no longer need; the MB still held two seconds after the last.
 */
static double
heaps_idle(void)
{
	enum { HEAPS = 45, M = 1024 * 1024 };
	const NSUInteger before = gDevice.currentAllocatedSize;
	NSMutableArray *heaps = [NSMutableArray array];
	MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:4096 height:3200
										  mipmapped:NO];

	td.storageMode = MTLStorageModePrivate;
	td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
	hd.storageMode = MTLStorageModePrivate;
	hd.size = [gDevice heapTextureSizeAndAlignWithDescriptor:td].size;
	for (int i = 0; i < HEAPS; i++) {
		@autoreleasepool {
			id<MTLHeap> heap = [gDevice newHeapWithDescriptor:hd];
			id<MTLTexture> t = [heap newTextureWithDescriptor:td];

			if (t == nil) {
				printf("GRAPH heaps_idle: no texture in heap %d, with %.0f MB held\n", i,
				       ((double)gDevice.currentAllocatedSize - (double)before) / M);
				return INFINITY;
			}
			[t makeAliasable];
			[heaps addObject:heap];
		}
	}
	[NSThread sleepForTimeInterval:2];
	const NSUInteger after = gDevice.currentAllocatedSize;

	return heaps.count == HEAPS ? fmax(0, ((double)after - (double)before) / M) : INFINITY;
}

/* ... and its finished command buffers: the MB that 400 of them hold, each with a graph run in it */
static double
buffers_kept(void)
{
	enum { N = 64, FIRST = 20, BUFFERS = 400, M = 1024 * 1024 };
	float a[N], got[N];
	NSArray *shape = @[ @(N) ];
	MPSGraph *g = [MPSGraph new];
	MPSGraphTensor *ta = [g placeholderWithShape:shape dataType:MPSDataTypeFloat32 name:nil];
	MPSGraphTensor *out = [g additionWithPrimaryTensor:ta secondaryTensor:ta name:nil];
	NSMutableArray *kept = [NSMutableArray array];
	NSUInteger before = 0;

	fill(a, N, 5);
	NSDictionary *feeds = @{ ta : data_of(a, shape) }, *results = @{ out : data_of(a, shape) };
	for (int i = 0; i < FIRST + BUFFERS; i++) {
		@autoreleasepool {
			MPSCommandBuffer *c = [MPSCommandBuffer commandBufferFromCommandQueue:gQueue];

			[g encodeToCommandBuffer:c feeds:feeds targetOperations:nil resultsDictionary:results executionDescriptor:nil];
			id<MTLCommandBuffer> root = c.rootCommandBuffer;
			[c commit];
			[root waitUntilCompleted];
			if (root.status != MTLCommandBufferStatusCompleted) {
				return INFINITY;
			}
			[kept addObject:root];
		}
		if (i == FIRST - 1) {
			before = gDevice.currentAllocatedSize;
		}
	}
	const NSUInteger after = gDevice.currentAllocatedSize;

	[[(MPSGraphTensorData *)results[out] mpsndarray] readBytes:got strideBytes:nil];
	for (int i = 0; i < N; i++) {
		if (got[i] != 2 * a[i]) {
			return INFINITY;
		}
	}
	return kept.count == FIRST + BUFFERS ? fmax(0, ((double)after - (double)before) / M) : INFINITY;
}

/* --- kernels of our own --- */

static NSString *const kKernels = @
	"#include <metal_stdlib>\n"
	"using namespace metal;\n"
	"kernel void pixels(device const uchar4 *in [[buffer(0)]], device uchar4 *a [[buffer(1)]], device half3 *b [[buffer(2)]],\n"
	"                   device half4 *c [[buffer(3)]], device ushort2 *d [[buffer(4)]], device uchar3 *e [[buffer(5)]],\n"
	"                   device packed_uchar4 *f [[buffer(6)]], device uchar *g [[buffer(7)]], uint i [[thread_position_in_grid]])\n"
	"{\n"
	"  uchar4 p = in[i];\n"
	"  a[i] = p.bgra + uchar4(1, 2, 3, 4);\n"
	"  b[i] = half3(p.xyz) / 2.0h;\n"
	"  c[i] = half4(p) * 1.5h;\n"
	"  d[i] = ushort2(p.xy) * ushort2(257, 3);\n"
	"  e[i] = p.zyx ^ uchar3(0x55);\n"
	"  f[i] = packed_uchar4(p.wzyx);\n"
	"  g[i] = p.x / 2 + p.w / 2;\n"
	"}\n"
	"kernel void lent(device uint *in [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]])\n"
	"{\n"
	"  out[i] = in[i] * 3 + 1;\n"
	"  in[i] ^= 0x55555555;\n"
	"}\n"
	"kernel void totals(device const float *in [[buffer(0)]], device float *out [[buffer(1)]], constant uint &width [[buffer(2)]],\n"
	"                   uint i [[thread_position_in_grid]])\n"
	"{\n"
	"  float4 sum[6][4];\n"
	"  for (uint r = 0; r < 6; r++) for (uint k = 0; k < 4; k++) sum[r][k] = float4(r, k, i, 1);\n"
	"  for (uint n = 0; n < width; n++) {\n"
	"    float4 v[4];\n"
	"    for (uint k = 0; k < 4; k++) v[k] = float4(in[i + 16 * n + 4 * k], in[i + 16 * n + 4 * k + 1], in[i + 16 * n + 4 * k + 2], in[i + 16 * n + 4 * k + 3]);\n"
	"    for (uint r = 0; r < 6; r++) for (uint k = 0; k < 4; k++) sum[r][k] += v[k] * float(r + 1) + v[(k + r) & 3].wzyx;\n"
	"  }\n"
	"  for (uint r = 0; r < 6; r++) {\n"
	"    if (r + (i & 7) >= 12) break;\n"
	"    device float4 *o = (device float4 *)(out + 96 * i + 16 * r);\n"
	"    for (uint k = 0; k < 4; k++) o[k] = sum[r][k] * 0.5f + sum[(r + 1) % 6][k];\n"
	"  }\n"
	"}\n";

/* kernel NAME over N threads with the COUNT buffers; false when it did not run */
static bool
kernel(NSString *name, id<MTLBuffer> __strong *buffers, int count, NSUInteger n)
{
	static id<MTLLibrary> library;
	NSError *err = nil;

	if (library == nil && (library = [gDevice newLibraryWithSource:kKernels options:nil error:&err]) == nil) {
		printf("GRAPH the kernels' source: %s\n", err.localizedDescription.UTF8String);
		return false;
	}
	id<MTLComputePipelineState> state = [gDevice newComputePipelineStateWithFunction:[library newFunctionWithName:name] error:&err];
	if (state == nil) {
		printf("GRAPH %s: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
		return false;
	}
	id<MTLCommandBuffer> cb = [gQueue commandBuffer];
	id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];

	[e setComputePipelineState:state];
	for (int i = 0; i < count; i++) {
		[e setBuffer:buffers[i] offset:0 atIndex:(NSUInteger)i];
	}
	[e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	return cb.status == MTLCommandBufferStatusCompleted;
}

/* how many numbers of 8 and 16 bits, alone and several at once, were written wrong */
static double
pixels(void)
{
	enum { N = 1 << 16 };
	static const NSUInteger size[8] = { 4, 4, 8, 8, 4, 4, 4, 1 };
	id<MTLBuffer> b[8];
	unsigned x = 1, wrong = 0;

	for (int i = 0; i < 8; i++) {
		b[i] = [gDevice newBufferWithLength:N * size[i] options:0];
		memset(b[i].contents, 0xee, N * size[i]);
	}
	uint8_t *in = b[0].contents;
	for (int i = 0; i < 4 * N; i++) {
		x = x * 1103515245 + 12345;
		in[i] = (uint8_t)(x >> 16);
	}
	if (!kernel(@"pixels", b, 8, N)) {
		return INFINITY;
	}
	const uint8_t *a = b[1].contents, *e = b[5].contents, *f = b[6].contents, *g = b[7].contents;
	const __fp16 *h3 = b[2].contents, *h4 = b[3].contents;
	const uint16_t *d = b[4].contents;
	for (int i = 0; i < N; i++) {
		const uint8_t *p = in + 4 * i;

		for (int k = 0; k < 4; k++) {
			wrong += a[4 * i + k] != (uint8_t)(p[k == 3 ? 3 : 2 - k] + k + 1);
			wrong += h4[4 * i + k] != (__fp16)(p[k] * 1.5f);
			wrong += f[4 * i + k] != p[3 - k];
		}
		for (int k = 0; k < 3; k++) {
			wrong += h3[4 * i + k] != (__fp16)(p[k] / 2.0f);
			wrong += e[4 * i + k] != (p[2 - k] ^ 0x55);
		}
		wrong += d[2 * i] != (uint16_t)(p[0] * 257);
		wrong += d[2 * i + 1] != p[1] * 3;
		wrong += g[i] != p[0] / 2 + p[3] / 2;
	}
	return wrong;
}

/* running totals in an array of a thread's own (384 bytes), filled and read by loops, some of them left out */
static double
totals(void)
{
	enum { N = 256, WIDTH = 5 };
	id<MTLBuffer> b[3] = { [gDevice newBufferWithLength:(N + 16 * WIDTH) * 4 options:0], [gDevice newBufferWithLength:N * 96 * 4 options:0],
			       [gDevice newBufferWithLength:4 options:0] };
	float *in = b[0].contents;
	const float *out = b[1].contents;
	double most = 0;

	fill(in, N + 16 * WIDTH, 31);
	for (int i = 0; i < N * 96; i++) {
		((float *)b[1].contents)[i] = -7;
	}
	*(uint32_t *)b[2].contents = WIDTH;
	if (!kernel(@"totals", b, 3, N)) {
		return INFINITY;
	}
	for (int i = 0; i < N; i++) {
		double sum[6][16];

		for (int r = 0; r < 6; r++) {
			for (int k = 0; k < 16; k++) {
				sum[r][k] = (double[]){ r, k / 4, i, 1 }[k % 4];
				for (int n = 0; n < WIDTH; n++) {
					const float *v = in + i + 16 * n;

					sum[r][k] += v[k] * (double)(r + 1) + v[4 * ((k / 4 + r) & 3) + 3 - k % 4];
				}
			}
		}
		for (int r = 0; r < 6; r++) {
			for (int k = 0; k < 16; k++) {
				const double want = r + (i & 7) >= 12 ? -7 : sum[r][k] * 0.5 + sum[(r + 1) % 6][k];

				most = fmax(most, fabs(out[96 * i + 16 * r + k] - want));
			}
		}
	}
	return most;
}

/* pages of the program's as a buffer; BYTES a multiple of 16 KB */
static id<MTLBuffer>
lend(NSUInteger bytes)
{
	void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);

	return p == MAP_FAILED ? nil : [gDevice newBufferWithBytesNoCopy:p length:bytes options:0
					 deallocator:^(void *q, NSUInteger n) { munmap(q, n); }];
}

/*
 * How many words were wrong of what the GPU read and wrote in such memory, a thousand times over in the same few pages:
 * at each submission the processors' caches hold what the program wrote just before, and old copies of what the GPU is
 * about to write.
 */
static double
lent(void)
{
	enum { N = 4096, ROUNDS = 1000 };
	id<MTLBuffer> b[2] = { lend(N * 4), lend(N * 4) };
	volatile uint32_t *in = b[0].contents, *out = b[1].contents;
	unsigned wrong = 0;

	for (uint32_t r = 0; r < ROUNDS; r++) {
		for (uint32_t i = 0; i < N; i++) {
			in[i] = i * 2654435761u + r;
			out[i] = r;
		}
		if (!kernel(@"lent", b, 2, N)) {
			return INFINITY;
		}
		for (uint32_t i = 0; i < N; i++) {
			const uint32_t was = i * 2654435761u + r;

			wrong += out[i] != was * 3 + 1;
			wrong += in[i] != (was ^ 0x55555555);
		}
	}
	return wrong;
}

/* milliseconds a small job takes that names 256 MB of such memory, the quickest of ten (13 when it all was pushed out of the caches) */
static double
lent_speed(void)
{
	id<MTLBuffer> b[2] = { lend(256 << 20), lend(16384) };
	double quickest = INFINITY;

	memset(b[0].contents, 1, 256 << 20);
	for (int r = 0; r < 10; r++) {
		const CFAbsoluteTime from = CFAbsoluteTimeGetCurrent();

		if (!kernel(@"lent", b, 2, 4096)) {
			return INFINITY;
		}
		quickest = fmin(quickest, 1e3 * (CFAbsoluteTimeGetCurrent() - from));
	}
	return quickest;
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
	{ "conv_half", conv_half, 3e-2 },
	{ "conv_speed", conv_speed, 60 },     /* (picoseconds, not a difference) */
	{ "net", net, 1e-4 },
	{ "heap_shared", heap_shared, 0 },
	{ "heap_memory", heap_memory, 24 },   /* (a quarter more for each: the steps the driver makes its buffers in) */
	{ "heaps_idle", heaps_idle, 8 },
	{ "buffers_kept", buffers_kept, 4 },
	{ "pixels", pixels, 0 },
	{ "totals", totals, 1e-4 },
	{ "lent", lent, 0 },
	{ "lent_speed", lent_speed, 5 },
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
