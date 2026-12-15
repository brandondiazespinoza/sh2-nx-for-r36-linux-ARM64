#define GL_LOADER_IMPL
#include "gl.h"
#include "../runtime/rt.h"

#define GL_DEFINE(type, name) type p_##name;
GL_FUNCS(GL_DEFINE)

/* 0 = desktop GL, else the ES version as major*10+minor (set by gl_context_open). */
int sh2_gl_es = 0;

void gl_load(void) {
#ifdef SH2_GLES
    /* GLES has no glClipControl, glPolygonMode, glClearDepth/glDepthRange
     * (double versions) and, below ES 3.2, no glDrawElementsBaseVertex.
     * Those entry points stay NULL and are never called under GLES (see
     * patches 0002/0004/0005/0006); only log them. The float depth
     * functions are required on every ES 3.x context. */
#define GL_LOAD_FN(type, name) if (!(p_##name = (type)SDL_GL_GetProcAddress(#name))) rt_log("GL: %s not available on this GLES driver", #name);
    GL_FUNCS(GL_LOAD_FN)
    if (!p_glClearDepthf || !p_glDepthRangef) rt_fatal("GLES build needs glClearDepthf/glDepthRangef");
    if (sh2_gl_es < 32) {
        if (!p_glDrawElementsBaseVertex)
            p_glDrawElementsBaseVertex = (PFNGLDRAWELEMENTSBASEVERTEXPROC)SDL_GL_GetProcAddress("glDrawElementsBaseVertexOES");
        if (!p_glDrawElementsBaseVertex)
            p_glDrawElementsBaseVertex = (PFNGLDRAWELEMENTSBASEVERTEXPROC)SDL_GL_GetProcAddress("glDrawElementsBaseVertexEXT");
    }
#else
#define GL_LOAD_FN(type, name) if (!(p_##name = (type)SDL_GL_GetProcAddress(#name))) rt_fatal("missing GL function " #name);
    GL_FUNCS(GL_LOAD_FN)
#endif
}
