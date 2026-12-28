#pragma once
// Host stub for GLES3: the renderer's entry points as no-op declarations,
// for the headless geometry checks (test_flight, test_mesh). glBufferData
// reports its upload to glstub_on_upload so a test can inspect the mesh.
#include <cstddef>

typedef unsigned int GLuint, GLenum, GLbitfield;
typedef int GLint, GLsizei;
typedef unsigned char GLboolean;
typedef ptrdiff_t GLsizeiptr;

#define GL_VERTEX_SHADER 0x8B31
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_ARRAY_BUFFER 0x8892
#define GL_STATIC_DRAW 0x88E4
#define GL_DYNAMIC_DRAW 0x88E8
#define GL_FLOAT 0x1406
#define GL_FALSE 0
#define GL_TRUE 1
#define GL_TRIANGLES 0x0004
#define GL_DEPTH_TEST 0x0B71
#define GL_BLEND 0x0BE2
#define GL_SRC_ALPHA 0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_DEPTH_BUFFER_BIT 0x0100

// the recorder a host test defines
void glstub_on_upload(const void* data, long bytes);

inline GLuint glCreateShader(GLenum) { return 1; }
inline void glShaderSource(GLuint, GLsizei, const char* const*, const GLint*) { }
inline void glCompileShader(GLuint) { }
inline void glGetShaderiv(GLuint, GLenum, GLint* ok) { if (ok) *ok = 1; }
inline void glGetShaderInfoLog(GLuint, GLsizei, GLsizei*, char*) { }
inline GLuint glCreateProgram() { return 1; }
inline void glAttachShader(GLuint, GLuint) { }
inline void glLinkProgram(GLuint) { }
inline void glGetProgramiv(GLuint, GLenum, GLint* ok) { if (ok) *ok = 1; }
inline void glGetProgramInfoLog(GLuint, GLsizei, GLsizei*, char*) { }
inline void glDeleteShader(GLuint) { }
inline GLint glGetUniformLocation(GLuint, const char*) { return -1; }
inline void glGenVertexArrays(GLsizei, GLuint* ids) { if (ids) *ids = 1; }
inline void glDeleteVertexArrays(GLsizei, GLuint*) { }
inline void glBindVertexArray(GLuint) { }
inline void glGenBuffers(GLsizei, GLuint* ids) { if (ids) *ids = 1; }
inline void glDeleteBuffers(GLsizei, GLuint*) { }
inline void glBindBuffer(GLenum, GLuint) { }
inline void glBufferData(GLenum, GLsizeiptr size, const void* data, GLenum) { glstub_on_upload(data, size); }
inline void glEnableVertexAttribArray(GLuint) { }
inline void glVertexAttribPointer(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*) { }
inline void glDrawArrays(GLenum, GLint, GLsizei) { }
inline void glUseProgram(GLuint) { }
inline void glUniform3f(GLint, float, float, float) { }
inline void glUniform1f(GLint, float) { }
inline void glUniform4f(GLint, float, float, float, float) { }
inline void glUniform4fv(GLint, GLsizei, const float*) { }
inline void glUniformMatrix4fv(GLint, GLsizei, GLboolean, const float*) { }
inline void glViewport(GLint, GLint, GLsizei, GLsizei) { }
inline void glClearColor(float, float, float, float) { }
inline void glClear(GLbitfield) { }
inline void glEnable(GLenum) { }
inline void glDisable(GLenum) { }
inline void glDepthMask(GLboolean) { }
inline void glBlendFunc(GLenum, GLenum) { }
