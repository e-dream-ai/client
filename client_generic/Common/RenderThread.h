#ifndef _RENDERTHREAD_H_
#define _RENDERTHREAD_H_

// Which threads draw frames, so code that must never block them can tell (#913).
// A network request on a render thread stops drawing until it finishes; on the Mac
// that thread is the main thread, so the whole app stops responding and macOS
// kills it. Each render thread marks itself on every frame; there can be one per
// display. The flag is per thread, so reading it needs no lock.
namespace RenderThread
{
inline thread_local bool tIsRenderThread = false;

inline void Mark() { tIsRenderThread = true; }

inline bool IsCurrent() { return tIsRenderThread; }
} // namespace RenderThread

#endif
