#pragma once

// ============================================================================
// InkPresenterDesktopCompat.h
// ============================================================================
// Minimal COM interface declarations for Windows DirectInk desktop hosting
// (normally provided by Windows SDK <InkPresenterDesktop.h>, which MinGW-w64 /
// MSYS2 clang64 headers currently omit).
//
// Interface layouts and GUIDs match Windows SDK 10.0.26100.0 InkPresenterDesktop.h.
// ============================================================================

#ifdef _WIN32

#include <unknwn.h>
#include <guiddef.h>

// {fabea3fc-b108-45b6-a9fc-8d08fa9f85cf}
inline constexpr GUID IID_IInkCommitRequestHandler_Compat = {
    0xfabea3fc, 0xb108, 0x45b6, {0xa9, 0xfc, 0x8d, 0x08, 0xfa, 0x9f, 0x85, 0xcf}
};

// {73f3c0d9-2e8b-48f3-895e-20cbd27b723b}
inline constexpr GUID IID_IInkPresenterDesktop_Compat = {
    0x73f3c0d9, 0x2e8b, 0x48f3, {0x89, 0x5e, 0x20, 0xcb, 0xd2, 0x7b, 0x72, 0x3b}
};

// {ccda0a9a-1b78-4632-bb96-97800662e26c}
inline constexpr GUID IID_IInkHostWorkItem_Compat = {
    0xccda0a9a, 0x1b78, 0x4632, {0xbb, 0x96, 0x97, 0x80, 0x06, 0x62, 0xe2, 0x6c}
};

// {4ce7d875-a981-4140-a1ff-ad93258e8d59}
inline constexpr GUID IID_IInkDesktopHost_Compat = {
    0x4ce7d875, 0xa981, 0x4140, {0xa1, 0xff, 0xad, 0x93, 0x25, 0x8e, 0x8d, 0x59}
};

// {062584a6-f830-4bdc-a4d2-0a10ab062b1d}
inline constexpr GUID CLSID_InkDesktopHost_Compat = {
    0x062584a6, 0xf830, 0x4bdc, {0xa4, 0xd2, 0x0a, 0x10, 0xab, 0x06, 0x2b, 0x1d}
};

struct IInkCommitRequestHandler : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE OnCommitRequested(void) = 0;
};

struct IInkPresenterDesktop : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE SetRootVisual(
        IUnknown* rootVisual,
        IUnknown* device) = 0;

    virtual HRESULT STDMETHODCALLTYPE SetCommitRequestHandler(
        IInkCommitRequestHandler* handler) = 0;

    virtual HRESULT STDMETHODCALLTYPE GetSize(
        float* width,
        float* height) = 0;

    virtual HRESULT STDMETHODCALLTYPE SetSize(
        float width,
        float height) = 0;

    virtual HRESULT STDMETHODCALLTYPE OnHighContrastChanged(void) = 0;
};

struct IInkHostWorkItem : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE Invoke(void) = 0;
};

struct IInkDesktopHost : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE QueueWorkItem(
        IInkHostWorkItem* workItem) = 0;

    virtual HRESULT STDMETHODCALLTYPE CreateInkPresenter(
        REFIID riid,
        void** ppv) = 0;

    virtual HRESULT STDMETHODCALLTYPE CreateAndInitializeInkPresenter(
        IUnknown* rootVisual,
        float width,
        float height,
        REFIID riid,
        void** ppv) = 0;
};

#ifdef __CRT_UUID_DECL
__CRT_UUID_DECL(IInkCommitRequestHandler, 0xfabea3fc, 0xb108, 0x45b6, 0xa9, 0xfc, 0x8d, 0x08, 0xfa, 0x9f, 0x85, 0xcf);
__CRT_UUID_DECL(IInkPresenterDesktop,     0x73f3c0d9, 0x2e8b, 0x48f3, 0x89, 0x5e, 0x20, 0xcb, 0xd2, 0x7b, 0x72, 0x3b);
__CRT_UUID_DECL(IInkHostWorkItem,         0xccda0a9a, 0x1b78, 0x4632, 0xbb, 0x96, 0x97, 0x80, 0x06, 0x62, 0xe2, 0x6c);
__CRT_UUID_DECL(IInkDesktopHost,          0x4ce7d875, 0xa981, 0x4140, 0xa1, 0xff, 0xad, 0x93, 0x25, 0x8e, 0x8d, 0x59);
#endif

#endif // _WIN32
