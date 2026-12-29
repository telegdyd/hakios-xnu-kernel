/*
 * gles_test: OpenGL ES 1.1, 2.0 and 3.0 as an app gets them, drawn off the screen and read back.
 *
 *   usage: gles_test [NAME...]            the scenes whose names begin so; none: all of them
 *          GLES_DUMP=DIR gles_test ...    and every shader GLEngine hands to Metal goes to DIR: N.glir as it is,
 *                                         N.air as Apple's libGLVMPlugin makes it (what the driver compiles)
 *
 * iOS has no OpenGL ES driver any more: GLEngine draws through Metal with Apple's AppleMetalGLRenderer.bundle, which the
 * graphics service names (IOGLESBundleName, MiniIOMobileFramebuffer.cpp), and so through graphics/arcturus. Each scene
 * draws into a 64 x 64 texture and compares single pixels with what the specification says they are; rows count from the
 * bottom, as OpenGL's do, so that a picture upside down fails. Then those of ES 2.0 again as "screen-NAME", into a
 * CAEAGLLayer's drawable, whose rows lie the other way up from a texture's. One line a scene, "GLES n scenes, n passed" at the end,
 * exit status 0 when all passed; a scene that is not done in 10 s ends the run with its stack.
 */
#import <Foundation/Foundation.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/EAGLDrawable.h>
#import <QuartzCore/QuartzCore.h>
#import <OpenGLES/ES1/gl.h>
#import <OpenGLES/ES1/glext.h>
#import <OpenGLES/ES3/gl.h>
#import <OpenGLES/ES3/glext.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SIZE 64

static unsigned failures;               /* of the scene running */
static char why[400];

static void
fail(const char *format, ...)
{
	va_list args;

	if (failures++ == 0) {
		va_start(args, format);
		vsnprintf(why, sizeof(why), format, args);
		va_end(args);
	}
}

/* the pixel at X, Y (from the bottom) is R G B A, each within TOLERANCE */
static void
expect(int x, int y, int r, int g, int b, int a, int tolerance, const char *what)
{
	GLubyte p[4] = { 1, 2, 3, 4 };

	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
	if (abs(p[0] - r) > tolerance || abs(p[1] - g) > tolerance || abs(p[2] - b) > tolerance || abs(p[3] - a) > tolerance) {
		fail("%s: %d,%d is %d %d %d %d, not %d %d %d %d", what, x, y, p[0], p[1], p[2], p[3], r, g, b, a);
	}
}

static GLuint
shader(GLenum kind, const char *source)
{
	GLuint s = glCreateShader(kind);
	GLint ok = 0;
	char log[300] = "";

	glShaderSource(s, 1, &source, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		fail("a shader does not compile: %s", log);
	}
	return s;
}

/* a program with position 0, colour 1 and texture coordinate 2, in use */
static GLuint
program(const char *vertex, const char *fragment)
{
	GLuint p = glCreateProgram();
	GLint ok = 0;
	char log[300] = "";

	glAttachShader(p, shader(GL_VERTEX_SHADER, vertex));
	glAttachShader(p, shader(GL_FRAGMENT_SHADER, fragment));
	glBindAttribLocation(p, 0, "position");
	glBindAttribLocation(p, 1, "colour");
	glBindAttribLocation(p, 2, "coordinate");
	glLinkProgram(p);
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		glGetProgramInfoLog(p, sizeof(log), NULL, log);
		fail("a program does not link: %s", log);
	}
	glUseProgram(p);
	return p;
}

static const GLfloat whole[] = { -1, -1, 1, -1, -1, 1, 1, 1 };          /* the whole picture, a strip */
static const GLfloat lower[] = { -1, -1, 1, -1, -1, 0, 1, 0 };          /* its lower half */
static const GLfloat corners[] = { 0, 0, 1, 0, 0, 1, 1, 1 };

static void
quad(const GLfloat *at)
{
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, at);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 0, corners);
	glEnableVertexAttribArray(2);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

#define FLAT_VERTEX "attribute vec4 position; void main() { gl_Position = position; }"
#define FLAT_FRAGMENT "precision mediump float; uniform vec4 c; void main() { gl_FragColor = c; }"
#define TEXTURE_VERTEX "attribute vec4 position; attribute vec2 coordinate; varying mediump vec2 t; " \
	"void main() { gl_Position = position; t = coordinate; }"
#define TEXTURE_FRAGMENT "precision mediump float; varying mediump vec2 t; uniform sampler2D s; " \
	"void main() { gl_FragColor = texture2D(s, t); }"

static void
colour(GLuint p, float r, float g, float b, float a)
{
	glUniform4f(glGetUniformLocation(p, "c"), r, g, b, a);
}

static GLuint
texture(GLenum inside, int width, int height, GLenum format, GLenum type, const void *pixels)
{
	GLuint t;

	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexImage2D(GL_TEXTURE_2D, 0, (GLint)inside, width, height, 0, format, type, pixels);
	return t;
}

/* --- the scenes --- */

static void
scene_clear(void)
{
	glClearColor(0.2f, 0.4f, 0.6f, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	expect(3, 3, 51, 102, 153, 255, 1, "the clear colour");
}

static void
scene_flat(void)
{
	GLuint p = program(FLAT_VERTEX, FLAT_FRAGMENT);

	colour(p, 1, 0.5f, 0, 1);
	quad(lower);
	expect(32, 8, 255, 128, 0, 255, 1, "the lower half");
	expect(32, 56, 0, 0, 0, 0, 0, "the upper half");
}

static void
scene_varying(void)
{
	static const GLubyte colours[] = { 255, 0, 0, 255, 255, 0, 0, 255, 0, 0, 255, 255, 0, 0, 255, 255 };
	static const GLfloat turn[16] = { 0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };    /* a quarter to the left */
	GLuint p = program("attribute vec4 position; attribute vec4 colour; uniform mat4 m; varying lowp vec4 v; "
	    "void main() { gl_Position = m * position; v = colour; }",
	    "varying lowp vec4 v; void main() { gl_FragColor = v; }");

	glUniformMatrix4fv(glGetUniformLocation(p, "m"), 1, GL_FALSE, turn);
	glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, 0, colours);
	glEnableVertexAttribArray(1);
	quad(whole);
	/* (red at the bottom, turned a quarter to the left: at the right) */
	expect(62, 32, 249, 0, 6, 255, 4, "the right edge");
	expect(1, 32, 6, 0, 249, 255, 4, "the left edge");
}

static void
scene_texture(void)
{
	static const GLubyte four[] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255 };

	program(TEXTURE_VERTEX, TEXTURE_FRAGMENT);
	texture(GL_RGBA, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, four);
	quad(whole);
	expect(8, 8, 255, 0, 0, 255, 0, "bottom left");
	expect(56, 8, 0, 255, 0, 255, 0, "bottom right");
	expect(8, 56, 0, 0, 255, 255, 0, "top left");
	expect(56, 56, 255, 255, 255, 255, 0, "top right");
}

/* the packed and the one-channel formats old games keep their pictures in */
static void
scene_formats(void)
{
	static const GLushort s4444 = 0x84cf, s5551 = 0x84c7, s565 = 0x84c7;    /* 8 4 c f; 16 19 3 1; 16 38 7 */
	static const GLubyte bytes[] = { 200, 100, 50, 77 };

	program(TEXTURE_VERTEX, TEXTURE_FRAGMENT);
	texture(GL_RGBA, 1, 1, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, &s4444);
	quad(whole);
	expect(8, 8, 136, 68, 204, 255, 1, "4444");
	texture(GL_RGBA, 1, 1, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, &s5551);
	quad(whole);
	expect(8, 8, 132, 156, 25, 255, 1, "5551");
	texture(GL_RGB, 1, 1, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, &s565);
	quad(whole);
	expect(8, 8, 132, 154, 58, 255, 1, "565");
	texture(GL_RGB, 1, 1, GL_RGB, GL_UNSIGNED_BYTE, bytes);
	quad(whole);
	expect(8, 8, 200, 100, 50, 255, 0, "RGB");
	texture(GL_LUMINANCE, 1, 1, GL_LUMINANCE, GL_UNSIGNED_BYTE, bytes);
	quad(whole);
	expect(8, 8, 200, 200, 200, 255, 0, "luminance");
	texture(GL_LUMINANCE_ALPHA, 1, 1, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, bytes);
	quad(whole);
	expect(8, 8, 200, 200, 200, 100, 0, "luminance and alpha");
	texture(GL_ALPHA, 1, 1, GL_ALPHA, GL_UNSIGNED_BYTE, bytes);
	quad(whole);
	expect(8, 8, 0, 0, 0, 200, 0, "alpha");
	texture(GL_RGBA, 1, 1, GL_BGRA_EXT, GL_UNSIGNED_BYTE, bytes);
	quad(whole);
	expect(8, 8, 50, 100, 200, 77, 0, "BGRA");
}

static void
scene_mipmaps(void)
{
	GLubyte pixels[16 * 16 * 4];

	for (int i = 0; i < 16 * 16; i++) {
		memset(pixels + 4 * i, ((i ^ i / 16) & 1) ? 255 : 0, 4);
	}
	program(TEXTURE_VERTEX, "precision mediump float; varying mediump vec2 t; uniform sampler2D s; "
	    "void main() { gl_FragColor = texture2D(s, t, 3.0); }");
	texture(GL_RGBA, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	glGenerateMipmap(GL_TEXTURE_2D);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
	glHint(GL_GENERATE_MIPMAP_HINT, GL_NICEST);
	glViewport(0, 0, 16, 16);
	quad(whole);
	expect(8, 8, 128, 128, 128, 128, 2, "level 3 of a chessboard");
}

static void
scene_cube(void)
{
	GLuint t, p;

	p = program("attribute vec4 position; void main() { gl_Position = position; }",
	    "precision mediump float; uniform vec3 d; uniform samplerCube s; void main() { gl_FragColor = textureCube(s, d); }");
	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_CUBE_MAP, t);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	for (int face = 0; face < 6; face++) {
		GLubyte c[4] = { (GLubyte)(40 * face), 10, 20, 255 };

		glTexImage2D((GLenum)(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face), 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, c);
	}
	for (int face = 0; face < 6; face++) {
		float d[3] = { 0.1f, 0.1f, 0.1f };

		d[face / 2] = face & 1 ? -1 : 1;
		glUniform3fv(glGetUniformLocation(p, "d"), 1, d);
		quad(whole);
		expect(8, 8, 40 * face, 10, 20, 255, 0, "a cube's face");
	}
}

static void
scene_blend(void)
{
	GLuint p = program(FLAT_VERTEX, FLAT_FRAGMENT);

	glClearColor(0, 0, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	colour(p, 1, 0, 0, 0.25f);
	quad(lower);
	expect(8, 8, 64, 0, 191, 207, 2, "a quarter of red over blue");
	glBlendFunc(GL_ONE, GL_ONE);
	glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_FALSE);
	colour(p, 1, 1, 1, 1);
	quad(lower);
	expect(8, 8, 64, 255, 191, 207, 2, "green alone added");
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}

static void
scene_discard(void)
{
	program(TEXTURE_VERTEX, "precision mediump float; varying mediump vec2 t; "
	    "void main() { if (t.x < 0.5) discard; gl_FragColor = vec4(t, 0.0, 1.0); }");
	quad(whole);
	expect(8, 48, 0, 0, 0, 0, 0, "what is discarded");
	expect(48, 48, 193, 193, 0, 255, 3, "what is not");
}

static void
scene_position(void)
{
	program(FLAT_VERTEX, "precision highp float; void main() { gl_FragColor = vec4(gl_FragCoord.xy / 64.0, "
	    "gl_FrontFacing ? 1.0 : 0.0, 1.0); }");
	quad(whole);
	expect(8, 48, 34, 193, 255, 255, 2, "gl_FragCoord from the bottom, the front to us");
}

static void
scene_culling(void)
{
	GLuint p = program(FLAT_VERTEX, FLAT_FRAGMENT);

	glEnable(GL_CULL_FACE);
	colour(p, 1, 1, 1, 1);
	glCullFace(GL_FRONT);
	quad(whole);
	expect(8, 8, 0, 0, 0, 0, 0, "the front culled");
	glCullFace(GL_BACK);
	quad(whole);
	expect(8, 8, 255, 255, 255, 255, 0, "the back culled");
}

static void
scene_scissor(void)
{
	GLuint p = program(FLAT_VERTEX, FLAT_FRAGMENT);

	glEnable(GL_SCISSOR_TEST);
	glScissor(0, 0, 32, 16);
	glClearColor(1, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	expect(8, 8, 255, 0, 0, 255, 0, "a clear inside the scissor");
	expect(8, 20, 0, 0, 0, 0, 0, "a clear above it");
	expect(40, 8, 0, 0, 0, 0, 0, "a clear beside it");
	glDisable(GL_SCISSOR_TEST);
	glViewport(32, 48, 32, 16);
	colour(p, 0, 1, 0, 1);
	quad(whole);
	expect(40, 56, 0, 255, 0, 255, 0, "a viewport at the top right");
	expect(40, 40, 0, 0, 0, 0, 0, "below it");
}

static void
scene_depth(void)
{
	static const GLfloat near[] = { -1, -1, -0.5f, 1, -1, -0.5f, -1, 0, -0.5f, 1, 0, -0.5f };
	static const GLfloat far[] = { -1, -1, 0.5f, 1, -1, 0.5f, -1, 1, 0.5f, 1, 1, 0.5f };
	GLuint p = program(FLAT_VERTEX, FLAT_FRAGMENT);

	glEnable(GL_DEPTH_TEST);
	glEnableVertexAttribArray(0);
	colour(p, 1, 0, 0, 1);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, near);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	colour(p, 0, 1, 0, 1);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, far);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	expect(8, 8, 255, 0, 0, 255, 0, "the nearer one");
	expect(8, 56, 0, 255, 0, 255, 0, "the farther one where nothing hides it");
	/* -1 to 1 becomes the depth range: -0.5 a quarter of the way from 0 to 1, or from 0.5 to 1 */
	program(FLAT_VERTEX, "precision highp float; void main() { gl_FragColor = vec4(gl_FragCoord.z, 0.0, 0.0, 1.0); }");
	glDisable(GL_DEPTH_TEST);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, near);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	expect(8, 8, 64, 0, 0, 255, 1, "the depth of -0.5");
	glDepthRangef(0.5f, 1);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	expect(8, 8, 159, 0, 0, 255, 1, "the depth of -0.5 in the range 0.5 to 1");
}

static void
scene_stencil(void)
{
	GLuint p = program(FLAT_VERTEX, FLAT_FRAGMENT);

	glEnable(GL_STENCIL_TEST);
	glStencilFunc(GL_ALWAYS, 1, 0xff);
	glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
	colour(p, 1, 0, 0, 1);
	quad(lower);
	glStencilFunc(GL_EQUAL, 0, 0xff);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	colour(p, 0, 0, 1, 1);
	quad(whole);
	expect(8, 8, 255, 0, 0, 255, 0, "where the stencil was set");
	expect(8, 56, 0, 0, 255, 255, 0, "where it was not");
}

static void
scene_points(void)
{
	static const GLfloat at[] = { -0.5f, -0.5f, 0.5f, 0.5f };

	program("attribute vec4 position; void main() { gl_Position = position; gl_PointSize = 16.0; }",
	    "precision mediump float; void main() { gl_FragColor = vec4(gl_PointCoord, 0.0, 1.0); }");
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, at);
	glEnableVertexAttribArray(0);
	glDrawArrays(GL_POINTS, 0, 2);
	/* the first is 16 wide about 16,16; gl_PointCoord's t counts from the top */
	expect(10, 22, 40, 24, 0, 255, 10, "a point's upper left");
	expect(21, 10, 215, 215, 0, 255, 14, "a point's lower right");
	expect(30, 16, 0, 0, 0, 0, 0, "beside the point");
	expect(48, 48, 135, 120, 0, 255, 12, "the second point's middle");
}

static void
scene_lines(void)
{
	static const GLfloat at[] = { -1, 0.015625f, 1, 0.015625f };
	GLuint p = program(FLAT_VERTEX, FLAT_FRAGMENT);

	colour(p, 0, 1, 1, 1);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, at);
	glEnableVertexAttribArray(0);
	glDrawArrays(GL_LINES, 0, 2);
	expect(32, 32, 0, 255, 255, 255, 0, "a line across the middle");
	expect(32, 36, 0, 0, 0, 0, 0, "above it");
}

/* the two primitives Metal does not have in public: a fan about its first corner, a line back to where it began */
static void
scene_fans(void)
{
	static const GLfloat round[] = { -1, -1, 1, -1, 1, 0, -1, 0 };
	static const GLfloat loop[] = { -0.484375f, 0.265625f, 0.515625f, 0.265625f, 0.515625f, 0.765625f, -0.484375f, 0.765625f };
	GLuint p = program(FLAT_VERTEX, FLAT_FRAGMENT);

	colour(p, 1, 0, 0, 1);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, round);
	glEnableVertexAttribArray(0);
	glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
	expect(56, 4, 255, 0, 0, 255, 0, "a fan's first triangle");
	expect(8, 28, 255, 0, 0, 255, 0, "its second");
	expect(8, 36, 0, 0, 0, 0, 0, "above the fan");
	colour(p, 0, 1, 0, 1);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, loop);
	glDrawArrays(GL_LINE_LOOP, 0, 4);
	expect(32, 40, 0, 255, 0, 255, 0, "a loop's first line");
	expect(16, 48, 0, 255, 0, 255, 0, "the line that closes it");
	expect(32, 48, 0, 0, 0, 0, 0, "inside the loop");
}

/* derivatives across and up the picture, both of which grow with OpenGL's coordinates */
static void
scene_derivatives(void)
{
	program(FLAT_VERTEX, "#extension GL_OES_standard_derivatives : enable\nprecision highp float; "
	    "void main() { gl_FragColor = vec4(dFdx(gl_FragCoord.x) * 0.5, dFdy(gl_FragCoord.y) * 0.5, 0.0, 1.0); }");
	quad(whole);
	expect(8, 48, 128, 128, 0, 255, 1, "a step across and a step up");
}

/* four samples a pixel, resolved into the picture as Apple's extension does it: how a game smooths its edges */
static void
scene_samples(void)
{
	static const GLfloat step[] = { -1, -1, 1, -1, -1, 0.015625f, 1, 0.015625f };     /* to the middle of row 32 */
	GLuint p, frame, colours;
	GLint before;

	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &before);
	glGenFramebuffers(1, &frame);
	glBindFramebuffer(GL_FRAMEBUFFER, frame);
	glGenRenderbuffers(1, &colours);
	glBindRenderbuffer(GL_RENDERBUFFER, colours);
	glRenderbufferStorageMultisampleAPPLE(GL_RENDERBUFFER, 4, GL_RGBA8_OES, SIZE, SIZE);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, colours);
	glClear(GL_COLOR_BUFFER_BIT);
	p = program(FLAT_VERTEX, FLAT_FRAGMENT);
	colour(p, 1, 1, 0, 1);
	quad(step);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER_APPLE, (GLuint)before);
	glBindFramebuffer(GL_READ_FRAMEBUFFER_APPLE, frame);
	glResolveMultisampleFramebufferAPPLE();
	glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)before);
	expect(8, 8, 255, 255, 0, 255, 0, "the lower half, resolved");
	expect(8, 56, 0, 0, 0, 0, 0, "the upper half");
	expect(8, 32, 128, 128, 0, 128, 2, "the row the edge goes through");
}

/* indices and buffer objects; the buffer is written again between two draws of one frame, which must not change the first */
static void
scene_buffers(void)
{
	static const GLushort order[] = { 0, 1, 2, 2, 1, 3 };
	static const GLfloat upper[] = { -1, 0, 1, 0, -1, 1, 1, 1 };
	GLuint p = program(FLAT_VERTEX, FLAT_FRAGMENT), b[2];

	glGenBuffers(2, b);
	glBindBuffer(GL_ARRAY_BUFFER, b[0]);
	glBufferData(GL_ARRAY_BUFFER, sizeof(lower), lower, GL_DYNAMIC_DRAW);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b[1]);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(order), order, GL_STATIC_DRAW);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
	glEnableVertexAttribArray(0);
	colour(p, 1, 0, 0, 1);
	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL);
	glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(upper), upper);
	colour(p, 0, 1, 0, 1);
	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL);
	expect(8, 8, 255, 0, 0, 255, 0, "the first draw, with what the buffer held then");
	expect(8, 56, 0, 255, 0, 255, 0, "the second");
	/* the same once the first has been handed over, by a mapping */
	glFlush();
	void *map = glMapBufferOES(GL_ARRAY_BUFFER, GL_WRITE_ONLY_OES);
	if (map == NULL) {
		fail("a buffer cannot be mapped (error %#x)", glGetError());
	} else {
		memcpy(map, lower, sizeof(lower));
		glUnmapBufferOES(GL_ARRAY_BUFFER);
		colour(p, 0, 0, 1, 1);
		glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL);
		expect(8, 8, 0, 0, 255, 255, 0, "after a mapping");
		expect(8, 56, 0, 255, 0, 255, 0, "and beside it");
	}
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
}

/* a texture drawn into and then drawn from, as a game's effects are */
static void
scene_target(void)
{
	GLuint p, t, frame;
	GLint before;

	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &before);
	t = texture(GL_RGBA, SIZE, SIZE, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &frame);
	glBindFramebuffer(GL_FRAMEBUFFER, frame);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	p = program(FLAT_VERTEX, FLAT_FRAGMENT);
	colour(p, 1, 0, 1, 1);
	quad(lower);
	glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)before);
	program(TEXTURE_VERTEX, TEXTURE_FRAGMENT);
	quad(whole);
	expect(8, 8, 255, 0, 255, 255, 0, "the lower half of a picture drawn before");
	expect(8, 56, 0, 0, 0, 255, 0, "its upper half");
}

/* control flow, arrays of uniforms, matrices and the functions of GLSL ES 1.00 */
static void
scene_glsl(void)
{
	GLfloat weights[8] = { 0.05f, 0.1f, 0.15f, 0.2f, 0.05f, 0.05f, 0.1f, 0.05f };   /* 0.75 */
	GLuint p = program("attribute vec4 position; attribute vec2 coordinate; uniform mat3 n; varying highp vec3 v; varying mediump vec2 t; "
	    "void main() { v = n * vec3(position.xy, 1.0); t = coordinate; gl_Position = position; }",
	    "precision highp float; uniform float w[8]; varying highp vec3 v; varying mediump vec2 t; "
	    "float sum() { float s = 0.0; for (int i = 0; i < 8; i++) { if (i == 7) continue; s += w[i]; } return s + w[7]; } "
	    "void main() { float r = clamp(length(normalize(v)), 0.0, 1.0); "
	    "gl_FragColor = vec4(r, sum(), mix(0.0, 1.0, step(0.5, fract(t.y * 1.0))), pow(2.0, -1.0)); }");

	glUniform1fv(glGetUniformLocation(p, "w"), 8, weights);
	glUniformMatrix3fv(glGetUniformLocation(p, "n"), 1, GL_FALSE, (GLfloat[]){ 1, 0, 0, 0, 1, 0, 0, 0, 1 });
	quad(whole);
	expect(8, 8, 255, 191, 0, 128, 2, "a loop over uniforms");
	expect(8, 56, 255, 191, 255, 128, 2, "a step up the picture");
}

/* OpenGL ES 1.1: no shaders at all; GLEngine writes them from its state */
static void
scene1_fixed(void)
{
	static const GLubyte colours[] = { 255, 0, 0, 255, 255, 0, 0, 255, 0, 0, 255, 255, 0, 0, 255, 255 };

	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0, SIZE, 0, SIZE, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glScalef(SIZE, SIZE, 1);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, corners);
	glColorPointer(4, GL_UNSIGNED_BYTE, 0, colours);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	expect(32, 1, 249, 0, 6, 255, 4, "the bottom");
	expect(32, 62, 6, 0, 249, 255, 4, "the top");
}

static void
scene1_texture(void)
{
	static const GLubyte four[] = { 255, 255, 255, 255, 255, 255, 255, 0, 255, 255, 255, 255, 255, 255, 255, 0 };

	glEnable(GL_TEXTURE_2D);
	texture(GL_RGBA, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, four);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_ALPHA_TEST);
	glAlphaFunc(GL_GREATER, 0.5f);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, whole);
	glTexCoordPointer(2, GL_FLOAT, 0, corners);
	glColor4f(0, 1, 0.5f, 1);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	expect(8, 8, 0, 255, 128, 255, 1, "the colour times the texture");
	expect(56, 8, 0, 0, 0, 0, 0, "what the alpha test takes away");
}

/* OpenGL ES 3.0 */
static void
scene3_blocks(void)
{
	static const GLfloat block[8] = { 0.25f, 0.5f, 0.75f, 1, 0, 0, 0, 0 };
	GLuint array, buffer, p = program("#version 300 es\nlayout(location = 0) in vec4 position; flat out int which; "
	    "void main() { which = gl_InstanceID; gl_Position = vec4(position.x, (position.y + 1.0) * 0.5 - float(1 - gl_InstanceID), position.zw); }",
	    "#version 300 es\nprecision highp float; layout(std140) uniform Block { vec4 c; vec4 d; }; flat in int which; "
	    "layout(location = 0) out vec4 o; void main() { o = which == 0 ? c : c.bgra; }");

	glGenVertexArrays(1, &array);
	glBindVertexArray(array);
	glGenBuffers(1, &buffer);
	glBindBuffer(GL_ARRAY_BUFFER, buffer);
	glBufferData(GL_ARRAY_BUFFER, sizeof(whole), whole, GL_STATIC_DRAW);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
	glEnableVertexAttribArray(0);
	glGenBuffers(1, &buffer);
	glBindBufferBase(GL_UNIFORM_BUFFER, 0, buffer);
	glBufferData(GL_UNIFORM_BUFFER, sizeof(block), block, GL_STATIC_DRAW);
	glUniformBlockBinding(p, glGetUniformBlockIndex(p, "Block"), 0);
	glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, 2);
	expect(8, 8, 64, 128, 191, 255, 1, "the first instance");
	expect(8, 56, 191, 128, 64, 255, 1, "the second");
	glBindVertexArray(0);
}

static void
scene3_textures(void)
{
	static const GLubyte layers[8] = { 10, 20, 30, 255, 40, 50, 60, 255 };
	static const GLfloat half[4] = { 0.5f, 0.25f, 0.125f, 1 };
	GLuint t, p = program("#version 300 es\nlayout(location = 0) in vec4 position; void main() { gl_Position = position; }",
	    "#version 300 es\nprecision highp float; precision highp sampler2DArray; uniform sampler2DArray s; uniform float l; out vec4 o; "
	    "void main() { o = texture(s, vec3(0.5, 0.5, l)); }");

	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D_ARRAY, t);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 1, 1, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, layers);
	glUniform1f(glGetUniformLocation(p, "l"), 1);
	quad(whole);
	expect(8, 8, 40, 50, 60, 255, 0, "an array's second layer");
	program("#version 300 es\nlayout(location = 0) in vec4 position; void main() { gl_Position = position; }",
	    "#version 300 es\nprecision highp float; uniform sampler2D s; out vec4 o; void main() { o = texelFetch(s, ivec2(0, 0), 0); }");
	texture(GL_RGBA16F, 1, 1, GL_RGBA, GL_FLOAT, half);
	quad(whole);
	expect(8, 8, 128, 64, 32, 255, 1, "a half-float texture");
}

static const struct scene {
	const char *name;
	int api;
	void (*draw)(void);
} scenes[] = {
	{ "clear", 2, scene_clear }, { "flat", 2, scene_flat }, { "varying", 2, scene_varying }, { "texture", 2, scene_texture },
	{ "formats", 2, scene_formats }, { "mipmaps", 2, scene_mipmaps }, { "cube", 2, scene_cube }, { "blend", 2, scene_blend },
	{ "discard", 2, scene_discard }, { "position", 2, scene_position }, { "culling", 2, scene_culling },
	{ "scissor", 2, scene_scissor }, { "depth", 2, scene_depth }, { "stencil", 2, scene_stencil }, { "points", 2, scene_points },
	{ "lines", 2, scene_lines }, { "fans", 2, scene_fans }, { "derivatives", 2, scene_derivatives }, { "samples", 2, scene_samples },
	{ "buffers", 2, scene_buffers }, { "target", 2, scene_target }, { "glsl", 2, scene_glsl },
	{ "es1-fixed", 1, scene1_fixed }, { "es1-texture", 1, scene1_texture },
	{ "es3-blocks", 3, scene3_blocks }, { "es3-textures", 3, scene3_textures },
};

/* --- GLES_DUMP: the shaders on their way into Metal --- */

static const char *dump_to;
static id (*made)(id, SEL, const uint32_t *, id, NSUInteger);

static void
dump_write(unsigned n, const char *kind, const void *bytes, size_t length)
{
	char path[256];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%03u.%s", dump_to, n, kind);
	if ((f = fopen(path, "wb")) != NULL) {
		fwrite(bytes, 1, length, f);
		fclose(f);
	}
}

/* (the first word is the length of what follows; the next says which kind it is) */
static id
dump_made(id self, SEL sel, const uint32_t *glir, id inputs, NSUInteger type)
{
	static unsigned count;
	unsigned n = count++;
	void *plugin = dlopen("/System/Library/Frameworks/OpenGLES.framework/libGLVMPlugin.dylib", RTLD_LAZY);
	void *llvm = dlopen("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib", RTLD_LAZY);
	void *(*generate)(void *, const void *, size_t) = plugin ? dlsym(plugin, "oglCodeGenServiceGenerateIR") : NULL;
	void *(*context)(void) = llvm ? dlsym(llvm, "LLVMContextCreate") : NULL;
	void *(*write)(void *) = llvm ? dlsym(llvm, "LLVMWriteBitcodeToMemoryBuffer") : NULL;
	char *(*text)(void *) = llvm ? dlsym(llvm, "LLVMPrintModuleToString") : NULL;
	const void *(*start)(void *) = llvm ? dlsym(llvm, "LLVMGetBufferStart") : NULL;
	size_t (*size)(void *) = llvm ? dlsym(llvm, "LLVMGetBufferSize") : NULL;

	dump_write(n, "glir", glir, 4 + glir[0]);
	if (generate && context && write && start && size) {
		void *module = generate(context(), glir + 1, glir[0]), *buffer = module ? write(module) : NULL;

		printf("shader %u: type %lu, kind %#x, %u bytes: %s\n", n, (unsigned long)type, glir[1], glir[0], buffer ? "a module" : "nothing");
		if (buffer) {
			char *readable = text ? text(module) : NULL;

			dump_write(n, "air", start(buffer), size(buffer));
			if (readable) dump_write(n, "ll", readable, strlen(readable));
		}
	} else {
		printf("shader %u: no translator (%p %p)\n", n, plugin, llvm);
	}
	return made(self, sel, glir, inputs, type);
}

static const char *scene_name;

/* a scene that goes on and on: where it is, and the end */
static void
stuck(int number)
{
	void *stack[48];
	int n = backtrace(stack, 48);

	(void)number;
	printf("SCENE %-18s FAIL: not done after 10 s, in:\n", scene_name);
	fflush(stdout);
	backtrace_symbols_fd(stack, n, STDOUT_FILENO);
	_exit(2);
}

int
main(int argc, char **argv)
{
	unsigned ran = 0, passed = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGALRM, stuck);
	if ((dump_to = getenv("GLES_DUMP")) != NULL) {
		/* (OpenGLES opens Metal with the first context) */
		dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW);
		Method m = class_getInstanceMethod(objc_getClass("_MTLDevice"), sel_getUid("newFunctionWithGLESIR:inputsDescription:functionType:"));

		if (m == NULL) {
			printf("no newFunctionWithGLESIR:inputsDescription:functionType: to look at\n");
		} else {
			made = (void *)method_setImplementation(m, (IMP)dump_made);
		}
	}
	const unsigned count = sizeof(scenes) / sizeof(scenes[0]);
	for (unsigned i = 0; i < 2 * count; i++) {
		const struct scene *s = &scenes[i % count];
		const BOOL screen = i >= count;
		GLuint frame, target, depth;
		GLenum error;
		char name[32];
		int asked = argc < 2;

		snprintf(name, sizeof(name), "%s%s", screen ? "screen-" : "", s->name);
		for (int a = 1; a < argc; a++) {
			asked |= strncmp(name, argv[a], strlen(argv[a])) == 0;
		}
		if (!asked || (screen && s->api != 2)) {
			continue;
		}
		ran++;
		failures = 0;
		scene_name = name;
		alarm(10);
		@autoreleasepool {
			EAGLContext *context = [[EAGLContext alloc] initWithAPI:(EAGLRenderingAPI)s->api];

			if (context == nil || ![EAGLContext setCurrentContext:context]) {
				fail("no OpenGL ES %d context", s->api);
			} else {
				@try {
					/* (ES 1.1's framebuffers are an extension with the same numbers and, in GLEngine, the same functions) */
					glGenTextures(1, &target);
					glBindTexture(GL_TEXTURE_2D, target);
					glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
					glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, SIZE, SIZE, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
					if (s->api == 1) {
						glGenFramebuffersOES(1, &frame);
						glBindFramebufferOES(GL_FRAMEBUFFER_OES, frame);
						glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, target, 0);
						error = glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES);
					} else {
						glGenFramebuffers(1, &frame);
						glBindFramebuffer(GL_FRAMEBUFFER, frame);
						if (screen) {
							/* (a layer in no window: its drawable is the same, and nobody shows it) */
							CAEAGLLayer *layer = [CAEAGLLayer layer];

							layer.bounds = CGRectMake(0, 0, SIZE, SIZE);
							layer.drawableProperties = @{ kEAGLDrawablePropertyRetainedBacking: @YES,
										      kEAGLDrawablePropertyColorFormat: kEAGLColorFormatRGBA8 };
							glGenRenderbuffers(1, &target);
							glBindRenderbuffer(GL_RENDERBUFFER, target);
							if (![context renderbufferStorage:GL_RENDERBUFFER fromDrawable:layer]) {
								fail("the layer gives no storage");
							}
							glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, target);
						} else {
							glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
						}
						glGenRenderbuffers(1, &depth);
						glBindRenderbuffer(GL_RENDERBUFFER, depth);
						glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8_OES, SIZE, SIZE);
						glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
						glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
						error = glCheckFramebufferStatus(GL_FRAMEBUFFER);
					}
					if (error != GL_FRAMEBUFFER_COMPLETE) {
						fail("the framebuffer is not complete: %#x", error);
					}
					glViewport(0, 0, SIZE, SIZE);
					glClearColor(0, 0, 0, 0);
					glClear(s->api == 1 ? GL_COLOR_BUFFER_BIT : GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
					s->draw();
					if ((error = glGetError()) != GL_NO_ERROR) {
						fail("an OpenGL error %#x", error);
					}
				} @catch (NSException *e) {
					fail("%s", [[e reason] UTF8String]);
				}
				if (i == 0) {
					printf("%s | %s | %s\n", glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION));
				}
			}
			[EAGLContext setCurrentContext:nil];
			[context release];
		}
		passed += failures == 0;
		printf("SCENE %-18s %s%s%s\n", name, failures ? "FAIL" : "PASS", failures ? ": " : "", failures ? why : "");
	}
	printf("GLES %u scenes, %u passed\n", ran, passed);
	return ran != passed;
}
