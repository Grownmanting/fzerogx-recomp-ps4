#include <type_traits>
// Resolves the GL entry points through whatever the host uses to look them up. Kept
// free of SDL so the EGL-only Android frontend can link it too.
#include "gl.h"
#include <cstring>


static const GLubyte* GLAD_API_PTR fallback_glGetStringi(GLenum name, GLuint index) {
    if (name != GL_EXTENSIONS || !glGetString) return nullptr;
    static char buf[8192];
    static const char* ptrs[256];
    static GLuint count = 0;
    static bool parsed = false;
    if (!parsed) {
        parsed = true;
        const char* exts = (const char*)glGetString(GL_EXTENSIONS);
        if (exts) {
            strncpy(buf, exts, sizeof(buf) - 1);
            buf[sizeof(buf) - 1] = '\0';
            char* p = buf;
            while (*p && count < 256) {
                while (*p == ' ') p++;
                if (!*p) break;
                ptrs[count++] = p;
                while (*p && *p != ' ') p++;
                if (*p) *p++ = '\0';
            }
        }
    }
    return index < count ? (const GLubyte*)ptrs[index] : nullptr;
}


struct SoftSampler {
    GLint wrap_s = GL_CLAMP_TO_EDGE;
    GLint wrap_t = GL_CLAMP_TO_EDGE;
    GLint min_filter = GL_LINEAR;
    GLint mag_filter = GL_LINEAR;
};
static SoftSampler g_soft_samplers[512];
static GLuint g_soft_sampler_next = 1;
static void GLAD_API_PTR noop_glGenSamplers(GLsizei n, GLuint* s) {
    if (!s) return;
    for (GLsizei i = 0; i < n; i++) {
        GLuint id = (g_soft_sampler_next < 512) ? g_soft_sampler_next++ : 1;
        g_soft_samplers[id] = SoftSampler{};
        s[i] = id;
    }
}
static void GLAD_API_PTR noop_glDeleteSamplers(GLsizei, const GLuint*) {}
static void GLAD_API_PTR noop_glSamplerParameteri(GLuint s, GLenum pname, GLint param) {
    if (s == 0 || s >= 512) return;
    if (pname == GL_TEXTURE_WRAP_S) g_soft_samplers[s].wrap_s = param;
    else if (pname == GL_TEXTURE_WRAP_T) g_soft_samplers[s].wrap_t = param;
    else if (pname == GL_TEXTURE_MIN_FILTER) g_soft_samplers[s].min_filter = param;
    else if (pname == GL_TEXTURE_MAG_FILTER) g_soft_samplers[s].mag_filter = param;
}
static void GLAD_API_PTR noop_glSamplerParameterf(GLuint, GLenum, GLfloat) {}
static void GLAD_API_PTR noop_glBindSampler(GLuint unit, GLuint s) {
    if (!glTexParameteri) return;
    if (glActiveTexture) glActiveTexture(GL_TEXTURE0 + unit);
    const SoftSampler& ss = (s > 0 && s < 512) ? g_soft_samplers[s] : SoftSampler{};
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, ss.wrap_s);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, ss.wrap_t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, ss.min_filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, ss.mag_filter);
}

bool gl_has_tex_storage;   // the driver's own glTexStorage2D, not the fallback below
static void GLAD_API_PTR fallback_glTexStorage2D(GLenum target, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height) {
    if (!glTexImage2D) return;
    GLenum fmt = (internalformat == GL_DEPTH_COMPONENT32F || internalformat == GL_DEPTH_COMPONENT24 || internalformat == GL_DEPTH_COMPONENT16) ? GL_DEPTH_COMPONENT : GL_RGBA;
    GLenum type = (internalformat == GL_DEPTH_COMPONENT32F) ? GL_FLOAT : (fmt == GL_DEPTH_COMPONENT ? GL_UNSIGNED_INT : GL_UNSIGNED_BYTE);
    for (GLsizei i = 0; i < levels; i++) {
        GLsizei w = (width >> i) > 1 ? (width >> i) : 1;
        GLsizei h = (height >> i) > 1 ? (height >> i) : 1;
        glTexImage2D(target, i, internalformat, w, h, 0, fmt, type, nullptr);
    }
}

int gl_load_with(GLLoadProc proc) {
#if defined(__APPLE__) && !defined(GCN_GL_ES)
    (void)proc;
    return 41;  // linked directly against the system framework, which is 4.1
#else
    int v;
#ifdef GCN_GL_ES
    v = gladLoadGLES2((GLADloadfunc)proc);
    if (!glad_glGetStringi) glad_glGetStringi = fallback_glGetStringi;
    auto load_ext = [&](auto& fn, const char* a, const char* b = nullptr) {
        if (!fn && a) fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(proc(a));
        if (!fn && b) fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(proc(b));
    };
    load_ext(glad_glGenVertexArrays, "glGenVertexArrays", "glGenVertexArraysOES");
    load_ext(glad_glBindVertexArray, "glBindVertexArray", "glBindVertexArrayOES");
    load_ext(glad_glDeleteVertexArrays, "glDeleteVertexArrays", "glDeleteVertexArraysOES");
    load_ext(glad_glBindBufferBase, "glBindBufferBase");
    load_ext(glad_glBindBufferRange, "glBindBufferRange");
    load_ext(glad_glDrawBuffers, "glDrawBuffers", "glDrawBuffersEXT");
    load_ext(glad_glBlitFramebuffer, "glBlitFramebuffer", "glBlitFramebufferANGLE");
    load_ext(glad_glRenderbufferStorageMultisample, "glRenderbufferStorageMultisample", "glRenderbufferStorageMultisampleEXT");
    load_ext(glad_glTexImage3D, "glTexImage3D", "glTexImage3DOES");
    load_ext(glad_glTexSubImage3D, "glTexSubImage3D", "glTexSubImage3DOES");
    load_ext(glad_glGetUniformBlockIndex, "glGetUniformBlockIndex");
    load_ext(glad_glUniformBlockBinding, "glUniformBlockBinding");
    load_ext(glad_glDrawElementsInstanced, "glDrawElementsInstanced", "glDrawElementsInstancedEXT");
    load_ext(glad_glVertexAttribDivisor, "glVertexAttribDivisor", "glVertexAttribDivisorEXT");
    load_ext(glad_glGetProgramBinary, "glGetProgramBinary", "glGetProgramBinaryOES");
    load_ext(glad_glProgramBinary, "glProgramBinary", "glProgramBinaryOES");
    load_ext(glad_glBindSampler, "glBindSampler");
    load_ext(glad_glGenSamplers, "glGenSamplers");
    load_ext(glad_glDeleteSamplers, "glDeleteSamplers");
    load_ext(glad_glSamplerParameteri, "glSamplerParameteri");
    load_ext(glad_glSamplerParameterf, "glSamplerParameterf");
    load_ext(glad_glClearBufferfv, "glClearBufferfv");
    load_ext(glad_glClearBufferiv, "glClearBufferiv");
    load_ext(glad_glClearBufferuiv, "glClearBufferuiv");
    load_ext(glad_glClearBufferfi, "glClearBufferfi");
    load_ext(glad_glMapBufferRange, "glMapBufferRange", "glMapBufferRangeEXT");
    load_ext(glad_glUnmapBuffer, "glUnmapBuffer", "glUnmapBufferOES");
    load_ext(glad_glFlushMappedBufferRange, "glFlushMappedBufferRange", "glFlushMappedBufferRangeEXT");
    load_ext(glad_glVertexAttribIPointer, "glVertexAttribIPointer");
    load_ext(glad_glReadBuffer, "glReadBuffer");
    load_ext(glad_glInvalidateFramebuffer, "glInvalidateFramebuffer", "glDiscardFramebufferEXT");
    load_ext(glad_glTexStorage2D, "glTexStorage2D", "glTexStorage2DEXT");
    load_ext(glad_glTexStorage3D, "glTexStorage3D", "glTexStorage3DEXT");
    load_ext(glad_glCopyTexSubImage3D, "glCopyTexSubImage3D", "glCopyTexSubImage3DOES");
    load_ext(glad_glCompressedTexImage3D, "glCompressedTexImage3D", "glCompressedTexImage3DOES");
    load_ext(glad_glCompressedTexSubImage3D, "glCompressedTexSubImage3D", "glCompressedTexSubImage3DOES");
    load_ext(glad_glFramebufferTextureLayer, "glFramebufferTextureLayer");
    load_ext(glad_glGenQueries, "glGenQueries", "glGenQueriesEXT");
    load_ext(glad_glDeleteQueries, "glDeleteQueries", "glDeleteQueriesEXT");
    load_ext(glad_glBeginQuery, "glBeginQuery", "glBeginQueryEXT");
    load_ext(glad_glEndQuery, "glEndQuery", "glEndQueryEXT");
    load_ext(glad_glGetQueryiv, "glGetQueryiv", "glGetQueryivEXT");
    load_ext(glad_glGetQueryObjectuiv, "glGetQueryObjectuiv", "glGetQueryObjectuivEXT");
    load_ext(glad_glFenceSync, "glFenceSync");
    load_ext(glad_glClientWaitSync, "glClientWaitSync");
    load_ext(glad_glWaitSync, "glWaitSync");
    load_ext(glad_glDeleteSync, "glDeleteSync");
    load_ext(glad_glGetInteger64v, "glGetInteger64v");
    load_ext(glad_glGetBufferParameteri64v, "glGetBufferParameteri64v");
    load_ext(glad_glGenTransformFeedbacks, "glGenTransformFeedbacks");
    load_ext(glad_glDeleteTransformFeedbacks, "glDeleteTransformFeedbacks");
    load_ext(glad_glBindTransformFeedback, "glBindTransformFeedback");
    load_ext(glad_glBeginTransformFeedback, "glBeginTransformFeedback");
    load_ext(glad_glEndTransformFeedback, "glEndTransformFeedback");
    load_ext(glad_glTransformFeedbackVaryings, "glTransformFeedbackVaryings");
    load_ext(glad_glGetTransformFeedbackVarying, "glGetTransformFeedbackVarying");
    load_ext(glad_glPauseTransformFeedback, "glPauseTransformFeedback");
    load_ext(glad_glResumeTransformFeedback, "glResumeTransformFeedback");
    load_ext(glad_glDrawRangeElements, "glDrawRangeElements");
    load_ext(glad_glGetUniformIndices, "glGetUniformIndices");
    load_ext(glad_glGetActiveUniformsiv, "glGetActiveUniformsiv");
    load_ext(glad_glGetActiveUniformBlockiv, "glGetActiveUniformBlockiv");
    load_ext(glad_glGetActiveUniformBlockName, "glGetActiveUniformBlockName");
    load_ext(glad_glUniformMatrix2x3fv, "glUniformMatrix2x3fv");
    load_ext(glad_glUniformMatrix3x2fv, "glUniformMatrix3x2fv");
    load_ext(glad_glUniformMatrix2x4fv, "glUniformMatrix2x4fv");
    load_ext(glad_glUniformMatrix4x2fv, "glUniformMatrix4x2fv");
    load_ext(glad_glUniformMatrix3x4fv, "glUniformMatrix3x4fv");
    load_ext(glad_glUniformMatrix4x3fv, "glUniformMatrix4x3fv");
    load_ext(glad_glVertexAttribI4i, "glVertexAttribI4i");
    load_ext(glad_glVertexAttribI4ui, "glVertexAttribI4ui");
    load_ext(glad_glVertexAttribI4iv, "glVertexAttribI4iv");
    load_ext(glad_glVertexAttribI4uiv, "glVertexAttribI4uiv");
    load_ext(glad_glGetVertexAttribIiv, "glGetVertexAttribIiv");
    load_ext(glad_glGetVertexAttribIuiv, "glGetVertexAttribIuiv");
    load_ext(glad_glUniform1ui, "glUniform1ui");
    load_ext(glad_glUniform2ui, "glUniform2ui");
    load_ext(glad_glUniform3ui, "glUniform3ui");
    load_ext(glad_glUniform4ui, "glUniform4ui");
    load_ext(glad_glUniform1uiv, "glUniform1uiv");
    load_ext(glad_glUniform2uiv, "glUniform2uiv");
    load_ext(glad_glUniform3uiv, "glUniform3uiv");
    load_ext(glad_glUniform4uiv, "glUniform4uiv");
    load_ext(glad_glGetUniformuiv, "glGetUniformuiv");
    load_ext(glad_glGetFragDataLocation, "glGetFragDataLocation");
    load_ext(glad_glGetStringi, "glGetStringi");
    if (!glad_glBindSampler) glad_glBindSampler = noop_glBindSampler;
    if (!glad_glGenSamplers) glad_glGenSamplers = noop_glGenSamplers;
    if (!glad_glDeleteSamplers) glad_glDeleteSamplers = noop_glDeleteSamplers;
    if (!glad_glSamplerParameteri) glad_glSamplerParameteri = noop_glSamplerParameteri;
    if (!glad_glSamplerParameterf) glad_glSamplerParameterf = noop_glSamplerParameterf;
    gl_has_tex_storage = glad_glTexStorage2D != nullptr;
    if (!glad_glTexStorage2D) glad_glTexStorage2D = fallback_glTexStorage2D;
    // Below ES 3.2 the base-vertex draw is an extension, under its own suffixed name with
    // the same signature: ANGLE on Metal (GL ES 3.0) has both of these.
    if (v && !glDrawElementsBaseVertex) {
        if (glGetStringi) {
            GLint n = 0;
            glGetIntegerv(GL_NUM_EXTENSIONS, &n);
            for (GLint i = 0; i < n && !glDrawElementsBaseVertex; i++) {
                const char* e = (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i);
                if (e && !strcmp(e, "GL_OES_draw_elements_base_vertex"))
                    glad_glDrawElementsBaseVertex = (PFNGLDRAWELEMENTSBASEVERTEXPROC)proc("glDrawElementsBaseVertexOES");
                else if (e && !strcmp(e, "GL_EXT_draw_elements_base_vertex"))
                    glad_glDrawElementsBaseVertex = (PFNGLDRAWELEMENTSBASEVERTEXPROC)proc("glDrawElementsBaseVertexEXT");
            }
        } else if (glGetString) {
            const char* exts = (const char*)glGetString(GL_EXTENSIONS);
            if (exts && strstr(exts, "GL_OES_draw_elements_base_vertex"))
                glad_glDrawElementsBaseVertex = (PFNGLDRAWELEMENTSBASEVERTEXPROC)proc("glDrawElementsBaseVertexOES");
            else if (exts && strstr(exts, "GL_EXT_draw_elements_base_vertex"))
                glad_glDrawElementsBaseVertex = (PFNGLDRAWELEMENTSBASEVERTEXPROC)proc("glDrawElementsBaseVertexEXT");
        }
    }
#else
    v = gladLoadGL((GLADloadfunc)proc);
#endif
    if (!v) return 0;
    return GLAD_VERSION_MAJOR(v) * 10 + GLAD_VERSION_MINOR(v);
#endif
}

#if !defined(__APPLE__) && !defined(GCN_GL_ES)
#include <cstdio>
#include <map>
#include <string>

namespace {
using DebugProc = void(GLAD_API_PTR*)(GLenum, GLenum, GLuint, GLenum, GLsizei, const GLchar*, const void*);
constexpr GLenum kDebugOutput = 0x92E0, kDebugOutputSync = 0x8242;
constexpr GLenum kTypeError = 0x824C, kSevHigh = 0x9146, kSevMedium = 0x9147;

void GLAD_API_PTR on_debug(GLenum, GLenum type, GLuint id, GLenum severity, GLsizei, const GLchar* msg, const void*) {
    if (type != kTypeError && severity != kSevHigh && severity != kSevMedium) return;
    static std::map<GLuint, unsigned> seen;
    const unsigned n = ++seen[id];
    if (n == 1 || n == 10 || n == 100 || n == 1000 || n % 10000 == 0)
        fprintf(stderr, "[gl] %s%s (x%u)\n", type == kTypeError ? "error: " : "", msg, n);
}
}  // namespace

bool gl_debug_enable(GLLoadProc proc) {
    auto cb = (void(GLAD_API_PTR*)(DebugProc, const void*))proc("glDebugMessageCallback");
    if (!cb) return false;
    glEnable(kDebugOutput);
    glEnable(kDebugOutputSync);  // the message arrives inside the call that caused it
    cb(on_debug, nullptr);
    fprintf(stderr, "[gl] debug output on\n");
    return true;
}
#else
bool gl_debug_enable(GLLoadProc) { return false; }
#endif
