#include "focus.hpp"

#include <ole2.h>
#include <UIAutomation.h>
#include <oleauto.h>

#include <algorithm>
#include <cstring>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

namespace {

template <typename T> struct Com
{
    T* p = nullptr;
    ~Com() { if (p) p->Release(); }
    T** operator&() { return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

bool Sane(const RECT& r)
{
    return r.right >= r.left && r.bottom >= r.top && (r.right - r.left) < 20000 && (r.bottom - r.top) < 20000 &&
           !(r.left == 0 && r.top == 0 && r.right == 0 && r.bottom == 0);
}

bool FirstRect(IUIAutomationTextRange* range, RECT& out)
{
    SAFEARRAY* sa = nullptr;
    if (FAILED(range->GetBoundingRectangles(&sa)) || !sa) return false;
    bool ok = false;
    LONG lo = 0, hi = -1;
    SafeArrayGetLBound(sa, 1, &lo);
    SafeArrayGetUBound(sa, 1, &hi);
    if (hi - lo + 1 >= 4)
    {
        double* d = nullptr;
        if (SUCCEEDED(SafeArrayAccessData(sa, (void**)&d)))
        {
            out = { (LONG)d[0], (LONG)d[1], (LONG)(d[0] + std::max(1.0, d[2])), (LONG)(d[1] + std::max(1.0, d[3])) };
            ok = Sane(out);
            SafeArrayUnaccessData(sa);
        }
    }
    SafeArrayDestroy(sa);
    return ok;
}

} // namespace

struct FocusProbe::Impl
{
    IUIAutomation* uia = nullptr;
    int lastId[16]{};
    int lastLen = 0;
};

FocusProbe::FocusProbe() : impl_(new Impl)
{
    if (SUCCEEDED(CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IUIAutomation),
                                   (void**)&impl_->uia)) ||
        SUCCEEDED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IUIAutomation),
                                   (void**)&impl_->uia)))
    {
        // A hung application must not stall us for long.
        IUIAutomation2* u2 = nullptr;
        if (SUCCEEDED(impl_->uia->QueryInterface(__uuidof(IUIAutomation2), (void**)&u2)))
        {
            u2->put_ConnectionTimeout(500);
            u2->put_TransactionTimeout(500);
            u2->Release();
        }
    }
}

FocusProbe::~FocusProbe()
{
    if (impl_->uia) impl_->uia->Release();
    delete impl_;
}

bool FocusProbe::ElementChanged()
{
    if (!impl_->uia) return false;
    Com<IUIAutomationElement> el;
    if (FAILED(impl_->uia->GetFocusedElement(&el)) || !el) return false;
    SAFEARRAY* sa = nullptr;
    if (FAILED(el->GetRuntimeId(&sa)) || !sa) return false;
    LONG lo = 0, hi = -1;
    SafeArrayGetLBound(sa, 1, &lo);
    SafeArrayGetUBound(sa, 1, &hi);
    int n = std::min<int>(16, hi - lo + 1), id[16]{};
    int* d = nullptr;
    if (n > 0 && SUCCEEDED(SafeArrayAccessData(sa, (void**)&d)))
    {
        memcpy(id, d, n * sizeof(int));
        SafeArrayUnaccessData(sa);
    }
    SafeArrayDestroy(sa);
    bool changed = n != impl_->lastLen || memcmp(id, impl_->lastId, sizeof id) != 0;
    memcpy(impl_->lastId, id, sizeof id);
    impl_->lastLen = n;
    return changed;
}

FocusResult FocusProbe::Query(bool elementFallback)
{
    FocusResult r;
    Com<IUIAutomationElement> el;
    if (impl_->uia && SUCCEEDED(impl_->uia->GetFocusedElement(&el)) && el)
    {
        Com<IUIAutomationTextPattern2> tp;
        if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TextPattern2Id, __uuidof(IUIAutomationTextPattern2), (void**)&tp)) && tp)
        {
            BOOL active = FALSE;
            Com<IUIAutomationTextRange> caret;
            if (SUCCEEDED(tp->GetCaretRange(&active, &caret)) && caret)
            {
                if (FirstRect(caret.p, r.rect)) { r.method = "uia-caret"; r.ok = true; return r; }
                // A collapsed range often has no rectangle: take the character at the caret.
                Com<IUIAutomationTextRange> ch;
                if (SUCCEEDED(caret->Clone(&ch)) && ch && SUCCEEDED(ch->ExpandToEnclosingUnit(TextUnit_Character)) &&
                    FirstRect(ch.p, r.rect))
                {
                    r.rect.right = r.rect.left + 2;
                    r.method = "uia-caret";
                    r.ok = true;
                    return r;
                }
            }
        }
    }

    GUITHREADINFO gi{ sizeof gi };
    if (GetGUIThreadInfo(0, &gi) && gi.hwndCaret && !IsRectEmpty(&gi.rcCaret))
    {
        POINT a{ gi.rcCaret.left, gi.rcCaret.top }, b{ gi.rcCaret.right, gi.rcCaret.bottom };
        ClientToScreen(gi.hwndCaret, &a);
        ClientToScreen(gi.hwndCaret, &b);
        r.rect = { a.x, a.y, std::max(b.x, a.x + 1), std::max(b.y, a.y + 1) };
        if (Sane(r.rect)) { r.method = "win32-caret"; r.ok = true; return r; }
    }

    if (elementFallback && el)
    {
        RECT br{};
        if (SUCCEEDED(el->get_CurrentBoundingRectangle(&br)) && Sane(br) && br.right > br.left)
        {
            r.rect = br;
            r.method = "uia-element";
            r.ok = true;
        }
    }
    return r;
}
