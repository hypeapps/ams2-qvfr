#include "vectorxr_alert.h"

#include <commctrl.h>

#include <thread>

#include "common.h"
#include "ini_file.h"

namespace qvfr::vectorxr {

namespace {

constexpr int kCommonControlsManifest = 3;  // panel.rc

HRESULT CALLBACK OnDialog(HWND hwnd, UINT msg, WPARAM, LPARAM, LONG_PTR) {
    // Above the game's window, like the box of the serious findings.
    if (msg == TDN_CREATED) SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    return S_OK;
}

HRESULT Show(HMODULE self, BOOL& dontShow) {
    // TaskDialogIndirect is only in version 6 of the common controls, which a process gets through a manifest. The
    // game's own choice stays as it is: the manifest is active on this thread only.
    ACTCTXW ctx{sizeof(ctx)};
    ctx.dwFlags = ACTCTX_FLAG_HMODULE_VALID | ACTCTX_FLAG_RESOURCE_NAME_VALID;
    ctx.hModule = self;
    ctx.lpResourceName = MAKEINTRESOURCEW(kCommonControlsManifest);
    const HANDLE act = CreateActCtxW(&ctx);
    if (act == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    ULONG_PTR cookie = 0;
    HRESULT hr = E_FAIL;
    if (ActivateActCtx(act, &cookie)) {
        const HMODULE lib = LoadLibraryW(L"comctl32.dll");
        const auto show = lib ? (decltype(&TaskDialogIndirect))GetProcAddress(lib, "TaskDialogIndirect") : nullptr;
        if (show) {
            TASKDIALOGCONFIG c{sizeof(c)};
            c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
            c.pszWindowTitle = L"ams2-qvfr";
            c.pszMainIcon = TD_WARNING_ICON;
            c.pszMainInstruction = L"VectorXR is on";
            c.pszContent = L"On some PCs the picture in the headset stutters with it. If it does on yours, disable VectorXR and "
                           L"restart the game.\n\n"
                           L"The game keeps running.";
            c.dwCommonButtons = TDCBF_OK_BUTTON;
            c.pszVerificationText = L"Don't show this again";
            c.pfCallback = OnDialog;
            hr = show(&c, nullptr, nullptr, &dontShow);
        }
        DeactivateActCtx(0, cookie);
    }
    ReleaseActCtx(act);
    return hr;
}

void Run(HMODULE self) {
    BOOL dontShow = FALSE;
    const HRESULT hr = Show(self, dontShow);
    if (FAILED(hr)) {
        Log("VectorXR alert: could not be shown (0x%08lX)", (unsigned long)hr);
        return;
    }
    Log("VectorXR alert: closed%s", dontShow ? ", don't show again" : "");
    if (!dontShow) return;
    config::IniFile ini;
    if (!ini.Load(IniFile())) {
        Log("VectorXR alert: ERROR: could not read %s", Narrow(IniFile().wstring()).c_str());
        return;
    }
    ini.Set("runtime", "vectorxr_alert", "0");
    if (!ini.Save(IniFile())) Log("VectorXR alert: ERROR: could not save %s", Narrow(IniFile().wstring()).c_str());
}

}  // namespace

void ShowAlert(HMODULE self) {
    std::thread([self] { Guarded("VectorXR alert", [&] { Run(self); }); }).detach();
}

}  // namespace qvfr::vectorxr
