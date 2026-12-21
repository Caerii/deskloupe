// Where the keyboard focus is on screen: the text caret if the focused control
// exposes one, else the focused control. UI Automation first, then the Win32
// caret. Used only while zoomed, to keep what you type in view.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

struct FocusResult
{
    RECT rect{};
    const char* method = "none";   // "uia-caret", "win32-caret", "uia-element"
    bool ok = false;
};

class FocusProbe
{
public:
    FocusProbe();   // call on an MTA thread; owns its UI Automation client
    ~FocusProbe();
    // elementFallback: fall back to the focused control's rectangle (only
    // useful when focus moved to another control).
    FocusResult Query(bool elementFallback);
    bool ElementChanged();  // the focused control is not the one last queried

private:
    struct Impl;
    Impl* impl_;
};
