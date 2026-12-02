#include <windows.h>

#ifdef STEAM_DEPLOY_FIXTURE_DLL
__declspec(dllexport) int fixture(void) {
    return 7;
}
#else
static LRESULT CALLBACK fixture_window(HWND window, UINT message,
                                       WPARAM wparam, LPARAM lparam) {
    if (message == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

int wmain(int argc, wchar_t *argv[]) {
    if (argc < 2) return 1;
    if (argc == 3 && !LoadLibraryW(argv[2])) return 2;
    if (!LoadLibraryW(L"compile_real.dll") || !LoadLibraryW(L"LLVM-C.dll")) return 3;

    HINSTANCE instance = GetModuleHandleW(NULL);
    const wchar_t class_name[] = L"tc-toolkit Steam deployment fixture";
    WNDCLASSW window_class = {0};
    window_class.lpfnWndProc = fixture_window;
    window_class.hInstance = instance;
    window_class.lpszClassName = class_name;
    if (!RegisterClassW(&window_class)) return 4;
    HWND window = CreateWindowExW(WS_EX_TOOLWINDOW, class_name, class_name,
                                 WS_OVERLAPPEDWINDOW, -32000, -32000, 100, 100,
                                 NULL, NULL, instance, NULL);
    if (!window) return 5;
    ShowWindow(window, SW_SHOWNOACTIVATE);
    const HANDLE ready = CreateFileW(argv[1], GENERIC_WRITE, 0, NULL, CREATE_NEW,
                                     FILE_ATTRIBUTE_NORMAL, NULL);
    if (ready == INVALID_HANDLE_VALUE) return 6;
    CloseHandle(ready);

    MSG message;
    int result;
    while ((result = GetMessageW(&message, NULL, 0, 0)) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return result < 0 ? 7 : 0;
}
#endif
