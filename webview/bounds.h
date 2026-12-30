// What webview checks of what the pages' processes tell it, with nothing of
// WebKit in it: tests/fuzz/webview_bounds.c builds it on the host.
#pragma once
#include <stdint.h>
#include <string.h>

// Whether path is folder or something in it.
static inline int wv_inside(const char *path, const char *folder)
{
    size_t n = strlen(folder);
    return !strncmp(path, folder, n) && (path[n] == '/' || !path[n]);
}

// A path with one way to write it: "/a//b", "/a/./b" and "/a/c/../b" are not
// told apart from what they are by comparing texts.
static inline int wv_plain(const char *path)
{
    if (path[0] != '/')
        return 0;
    for (const char *at = path; *at; ) {   // at a '/'
        size_t n = strcspn(at + 1, "/");
        if ((!n && at[1]) || (n == 1 && at[1] == '.') || (n == 2 && at[1] == '.' && at[2] == '.'))
            return 0;
        at += 1 + n;
    }
    return 1;
}

// A frame's rows are as long as its width: a process may say a byte a pixel
// (WebKit lets it), and the rows would be read past their end.
static inline int wv_rows(uint32_t stride, int width, int height)
{
    return width > 0 && height > 0 && stride / 4u >= (uint32_t)width;
}

// The part of what changed (x, y, w x h) that is in mw x mh: 0 none.
static inline int wv_clip(int x, int y, int w, int h, int mw, int mh, int *x0, int *y0, int *x1, int *y1)
{
    int64_t ex = (int64_t)x + w, ey = (int64_t)y + h;
    *x0 = x < 0 ? 0 : x;
    *y0 = y < 0 ? 0 : y;
    if (ex > mw)
        ex = mw;
    if (ey > mh)
        ey = mh;
    if (ex <= *x0 || ey <= *y0)
        return 0;
    *x1 = (int)ex;
    *y1 = (int)ey;
    return 1;
}
