#include "common/ClipboardShare.h"

#include <shellapi.h>
#include <shlobj.h>
#include <strsafe.h>
#include <wrl.h>

namespace {

using namespace ClipboardFiles;
using namespace Microsoft::WRL;

constexpr CLSID ShareMenuClass = {0x6745d297, 0xbbac, 0x448b, {0xa7, 0xbf, 0x36, 0x2d, 0xb8, 0x03, 0x41, 0x6f}};
constexpr wchar_t Registration[] = L"Software\\Classes\\CLSID\\{6745D297-BBAC-448B-A7BF-362DB803416F}";
constexpr UINT CommandCount = 2;
volatile LONG objectCount = 0;

struct Command {
    const char* verb;
    const wchar_t* wideVerb;
    const wchar_t* titleValue;
    const wchar_t* englishTitle;
    const wchar_t* chineseTitle;
};

constexpr Command commands[] = {
    {"UltraVNC-LAN.ShareCopy", L"UltraVNC-LAN.ShareCopy", L"ShareCopyTitle",
        L"UltraVNC-LAN - Share copy", L"UltraVNC-LAN - \u5171\u4eab\u590d\u5236"},
    {"UltraVNC-LAN.ShareCut", L"UltraVNC-LAN.ShareCut", L"ShareCutTitle",
        L"UltraVNC-LAN - Share cut", L"UltraVNC-LAN - \u5171\u4eab\u526a\u5207"},
};

bool ChineseUI()
{
    return GetUserDefaultUILanguage() == MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_SIMPLIFIED);
}

FORMATETC SelectionFormat()
{
    return {CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
}

class ShareMenu final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IShellExtInit, IContextMenu> {
public:
    ShareMenu() { InterlockedIncrement(&objectCount); }
    ~ShareMenu() { InterlockedDecrement(&objectCount); }

    IFACEMETHODIMP Initialize(PCIDLIST_ABSOLUTE, IDataObject* selection, HKEY) override
    {
        selection_ = selection;
        return S_OK;
    }

    IFACEMETHODIMP QueryContextMenu(HMENU menu, UINT position, UINT first, UINT last, UINT flags) override
    {
        auto format = SelectionFormat();
        if ((flags & (CMF_DEFAULTONLY | CMF_NOVERBS)) || !selection_ || selection_->QueryGetData(&format) != S_OK ||
            first > last || last - first + 1 < CommandCount)
            return S_OK;
        UINT inserted = 0;
        for (const auto& command : commands) {
            wchar_t title[128]{};
            DWORD bytes = sizeof(title);
            const bool hasTitle = RegGetValueW(HKEY_LOCAL_MACHINE, Registration, command.titleValue,
                RRF_RT_REG_SZ, nullptr, title, &bytes) == ERROR_SUCCESS && title[0];
            const wchar_t* label = hasTitle ? title : (ChineseUI() ? command.chineseTitle : command.englishTitle);
            if (!InsertMenuW(menu, position + inserted, MF_BYPOSITION | MF_STRING, first + inserted, label))
                break;
            ++inserted;
        }
        return MAKE_HRESULT(SEVERITY_SUCCESS, 0, inserted);
    }

    IFACEMETHODIMP GetCommandString(UINT_PTR offset, UINT type, UINT*, LPSTR name, UINT capacity) override
    {
        if (offset >= CommandCount)
            return E_INVALIDARG;
        if (type == GCS_VERBW)
            return StringCchCopyW(reinterpret_cast<LPWSTR>(name), capacity, commands[offset].wideVerb);
        if (type == GCS_VERBA)
            return StringCchCopyA(name, capacity, commands[offset].verb);
        return type == GCS_VALIDATEA || type == GCS_VALIDATEW ? S_OK : E_NOTIMPL;
    }

    IFACEMETHODIMP InvokeCommand(CMINVOKECOMMANDINFO* invocation) override
    {
        if (!invocation || invocation->cbSize < sizeof(*invocation))
            return E_INVALIDARG;
        UINT offset = CommandOffset(*invocation);
        if (offset >= CommandCount)
            return E_INVALIDARG;
        HRESULT result = E_OUTOFMEMORY;
        try {
            result = SaveSelection(offset == 1);
        }
        catch (const std::bad_alloc&) {
        }
        if (FAILED(result) && !(invocation->fMask & CMIC_MASK_FLAG_NO_UI)) {
            wchar_t message[160]{};
            StringCchPrintfW(message, ARRAYSIZE(message),
                ChineseUI() ? L"\u65e0\u6cd5\u5171\u4eab\u6240\u9009\u6587\u4ef6\u6216\u6587\u4ef6\u5939\u3002\u9519\u8bef %08lX\u3002" :
                    L"The selected files or folders could not be shared. Error %08lX.", static_cast<unsigned long>(result));
            MessageBoxW(invocation->hwnd, message, L"UltraVNC-LAN", MB_OK | MB_ICONWARNING);
        }
        return result;
    }

private:
    static UINT CommandOffset(const CMINVOKECOMMANDINFO& invocation)
    {
        if (IS_INTRESOURCE(invocation.lpVerb))
            return LOWORD(reinterpret_cast<ULONG_PTR>(invocation.lpVerb));
        const auto* extended = reinterpret_cast<const CMINVOKECOMMANDINFOEX*>(&invocation);
        const bool unicode = invocation.cbSize >= sizeof(*extended) && (invocation.fMask & CMIC_MASK_UNICODE);
        for (UINT i = 0; i < CommandCount; ++i) {
            if (unicode ? (!IS_INTRESOURCE(extended->lpVerbW) && _wcsicmp(extended->lpVerbW, commands[i].wideVerb) == 0) :
                _stricmp(invocation.lpVerb, commands[i].verb) == 0)
                return i;
        }
        return CommandCount;
    }

    HRESULT SaveSelection(bool cut)
    {
        if (!selection_)
            return E_INVALIDARG;
        auto format = SelectionFormat();
        struct Medium {
            STGMEDIUM value{};
            ~Medium() { ReleaseStgMedium(&value); }
        } data;
        const auto result = selection_->GetData(&format, &data.value);
        if (FAILED(result))
            return result;
        if (data.value.tymed != TYMED_HGLOBAL || !data.value.hGlobal)
            return DV_E_FORMATETC;
        const auto drop = static_cast<HDROP>(data.value.hGlobal);
        const UINT count = DragQueryFileW(drop, UINT_MAX, nullptr, 0);
        if (!count || count > MaxClipboardPaths)
            return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);

        ClipboardPaths paths;
        paths.cut = cut;
        for (UINT index = 0; index < count; ++index) {
            const UINT length = DragQueryFileW(drop, index, nullptr, 0);
            if (!length || length > 32762)
                return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
            std::wstring path(length + 1, L'\0');
            if (DragQueryFileW(drop, index, path.data(), length + 1) != length)
                return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
            path.resize(length);
            paths.paths.push_back(std::move(path));
        }
        return SaveSharedSelection(paths);
    }

    ComPtr<IDataObject> selection_;
};

class MenuFactory final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IClassFactory> {
public:
    MenuFactory() { InterlockedIncrement(&objectCount); }
    ~MenuFactory() { InterlockedDecrement(&objectCount); }

    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID iid, void** output) override
    {
        if (!output)
            return E_POINTER;
        *output = nullptr;
        if (outer)
            return CLASS_E_NOAGGREGATION;
        const auto menu = Make<ShareMenu>();
        return menu ? menu.CopyTo(iid, output) : E_OUTOFMEMORY;
    }

    IFACEMETHODIMP LockServer(BOOL lock) override
    {
        if (lock)
            InterlockedIncrement(&objectCount);
        else
            InterlockedDecrement(&objectCount);
        return S_OK;
    }
};

}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void** output)
{
    if (!output)
        return E_POINTER;
    *output = nullptr;
    if (clsid != ShareMenuClass)
        return CLASS_E_CLASSNOTAVAILABLE;
    const auto factory = Make<MenuFactory>();
    return factory ? factory.CopyTo(iid, output) : E_OUTOFMEMORY;
}

STDAPI DllCanUnloadNow()
{
    return InterlockedCompareExchange(&objectCount, 0, 0) == 0 ? S_OK : S_FALSE;
}
