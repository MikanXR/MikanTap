#pragma once

// The OpenGL and EGL headers, for the Linux code that draws or holds textures.
// The functions come straight from libOpenGL and libEGL, so there is no loader.

#define GL_GLEXT_PROTOTYPES 1
#define EGL_EGLEXT_PROTOTYPES 1

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/glcorearb.h>

// glEGLImageTargetTexture2DOES, which makes a texture of an EGL image. It is an
// extension, so it is asked for by name. Null where the driver has none.
using GlImageTargetTexture= void (*)(GLenum target, void* image);

inline GlImageTargetTexture getImageTargetTexture()
{
	return reinterpret_cast<GlImageTargetTexture>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
}
