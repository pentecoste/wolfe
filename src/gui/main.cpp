// The graphical front end: a window with the patch canvas, an icon in the
// notification area, and the engine running underneath.
//
//   wolfe.exe                 open the window
//   wolfe.exe --tray          start hidden in the notification area
//   wolfe.exe --file <path>   keep the graph in this file instead of the usual one
//   wolfe.exe --selftest <report>   try the editor's gestures by itself (see selftest.h)
#include "app/controller.h"
#include "common.h"
#include "editor.h"
#include "selftest.h"
#include "shell.h"

#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"
#include "imgui.h"
#include "imnodes.h"

#include <d3d11.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND window, UINT message, WPARAM wParam, LPARAM lParam);

using namespace wolfe;

namespace {

const wchar_t* const kWindowClass = L"WolfeMainWindow";
const wchar_t* const kInstanceMutex = L"Local\\WolfeSingleInstance";
const UINT kTrayMessage = WM_APP + 1;   // something happened on the notification-area icon
const UINT kShowMessage = WM_APP + 2;   // a second copy was started: come to the front
const UINT kQuitMessage = WM_APP + 3;   // asked from outside to save and exit
enum { kMenuOpen = 1, kMenuExit = 2 };

// --- Direct3D 11 -----------------------------------------------------------

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
IDXGISwapChain* g_swapChain = nullptr;
ID3D11RenderTargetView* g_target = nullptr;

void createTarget() {
    ID3D11Texture2D* backBuffer = nullptr;
    if (SUCCEEDED(g_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) && backBuffer) {
        g_device->CreateRenderTargetView(backBuffer, nullptr, &g_target);
        backBuffer->Release();
    }
}

void releaseTarget() {
    if (g_target) {
        g_target->Release();
        g_target = nullptr;
    }
}

bool createGraphics(HWND window) {
    DXGI_SWAP_CHAIN_DESC description = {};
    description.BufferCount = 2;
    description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.OutputWindow = window;
    description.SampleDesc.Count = 1;
    description.Windowed = TRUE;
    description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL wanted[2] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL got;
    HRESULT result = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, wanted, 2, D3D11_SDK_VERSION,
                                                   &description, &g_swapChain, &g_device, &got, &g_context);
    if (FAILED(result)) {
        // No usable graphics card driver: draw in software.
        result = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, wanted, 2, D3D11_SDK_VERSION,
                                               &description, &g_swapChain, &g_device, &got, &g_context);
    }
    if (FAILED(result)) return false;
    createTarget();
    return g_target != nullptr;
}

void destroyGraphics() {
    if (g_context) {
        // Nothing of the old device may be kept waiting for a later release.
        g_context->ClearState();
        g_context->Flush();
    }
    releaseTarget();
    if (g_swapChain) g_swapChain->Release();
    if (g_context) g_context->Release();
    if (g_device) g_device->Release();
    g_swapChain = nullptr;
    g_context = nullptr;
    g_device = nullptr;
}

// After the computer sleeps, or the graphics driver restarts or is updated,
// the graphics device can be lost: from then on drawing does nothing and the
// window stays white. It is given a new one, and ImGui's renderer with it
// (which makes its textures again by itself). Without a device to be had,
// there is nothing drawn until the next try.
double g_nextGraphicsTry = 0;

bool restartGraphics(HWND window) {
    ImGui_ImplDX11_Shutdown();
    destroyGraphics();
    if (!createGraphics(window)) {
        destroyGraphics();
        g_nextGraphicsTry = nowSeconds() + 1.0;
        return false;
    }
    ImGui_ImplDX11_Init(g_device, g_context);
    return true;
}

// Each frame, after it is presented: whether the device is still there.
void checkGraphics(HWND window, HRESULT presented) {
    const HRESULT reason = g_device->GetDeviceRemovedReason();
    if (reason == S_OK && presented != DXGI_ERROR_DEVICE_REMOVED && presented != DXGI_ERROR_DEVICE_RESET) return;
    logLine("window: the graphics device was lost (present 0x%08lX, reason 0x%08lX), making a new one",
            (unsigned long)presented, (unsigned long)reason);
    if (restartGraphics(window)) logLine("window: drawing again");
    else logLine("window: no graphics device to be had yet, trying again every second");
}

// --- window and notification area ------------------------------------------

Controller* g_controller = nullptr;
NOTIFYICONDATAW g_trayIcon = {};
UINT g_taskbarCreated = 0;
bool g_selfTesting = false;  // the self-test provides the input: the real mouse and keyboard are ignored

bool isUserInput(UINT message) {
    return (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST) || (message >= WM_KEYFIRST && message <= WM_KEYLAST) ||
           message == WM_MOUSELEAVE || message == WM_NCMOUSEMOVE || message == WM_NCMOUSELEAVE ||
           message == WM_SETFOCUS || message == WM_KILLFOCUS || message == WM_INPUT;
}

void showWindow(HWND window) {
    ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(window);
}

// Exiting takes Wolfe's devices away from Windows, which moves the
// applications using them to the default device: easy to do by mistake, and
// annoying to undo. Asked first, every time the user exits.
bool userConfirmsExit(HWND window) {
    std::wstring names;
    if (g_controller) {
        for (const Node& node : g_controller->nodes()) {
            if (node.isWolfeDevice()) names += (names.empty() ? L"" : L", ") + toWide(node.label);
        }
    }
    const std::wstring text =
        names.empty() ? L"Exit Wolfe? Audio stops going through it."
                      : L"Exit Wolfe?\n\nIts devices (" + names +
                            L") will disappear from Windows, and applications using them will move to the default "
                            L"device until Wolfe starts again.";
    // The window may be hidden: then the question comes up on its own, in front.
    HWND owner = IsWindowVisible(window) ? window : nullptr;
    return MessageBoxW(owner, text.c_str(), L"Wolfe", MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SETFOREGROUND |
                                                          (owner ? 0 : MB_TOPMOST)) == IDOK;
}

void showTrayMenu(HWND window) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kMenuOpen, L"Open Wolfe");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuExit, L"Exit");
    SetMenuDefaultItem(menu, kMenuOpen, FALSE);
    POINT cursor;
    GetCursorPos(&cursor);
    SetForegroundWindow(window);  // otherwise the menu does not close when clicking elsewhere
    const int chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, cursor.x, cursor.y, 0, window, nullptr);
    DestroyMenu(menu);
    if (chosen == kMenuOpen) showWindow(window);
    if (chosen == kMenuExit && userConfirmsExit(window)) DestroyWindow(window);
}

LRESULT CALLBACK windowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    const bool ignored = g_selfTesting && isUserInput(message);
    if (!ignored && ImGui_ImplWin32_WndProcHandler(window, message, wParam, lParam)) return 1;

    if (message == g_taskbarCreated && g_taskbarCreated != 0) {
        Shell_NotifyIconW(NIM_ADD, &g_trayIcon);  // Explorer restarted and lost the icon
        return 0;
    }
    switch (message) {
        case WM_SIZE:
            if (g_device && wParam != SIZE_MINIMIZED) {
                releaseTarget();
                const HRESULT resized = g_swapChain->ResizeBuffers(0, LOWORD(lParam), HIWORD(lParam), DXGI_FORMAT_UNKNOWN, 0);
                if (SUCCEEDED(resized)) createTarget();
                // The main loop makes the graphics again.
                if (!g_target) {
                    logLine("window: nothing to draw on at %ux%u (resize 0x%08lX, device 0x%08lX)", LOWORD(lParam),
                            HIWORD(lParam), (unsigned long)resized, (unsigned long)g_device->GetDeviceRemovedReason());
                }
            }
            return 0;
        case WM_CLOSE:
            // The audio must keep flowing: closing only hides, unless the user turned that off.
            if (g_controller && g_controller->closeToTray()) ShowWindow(window, SW_HIDE);
            else if (g_selfTesting || userConfirmsExit(window)) DestroyWindow(window);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        case WM_ENDSESSION:
            // Windows is shutting down and may not leave time for the ordinary way out.
            if (wParam && g_controller) g_controller->save();
            return 0;
        case kShowMessage:
            showWindow(window);
            return 0;
        case kQuitMessage:
            DestroyWindow(window);
            return 0;
        case kTrayMessage:
            if (LOWORD(lParam) == WM_LBUTTONUP || LOWORD(lParam) == WM_LBUTTONDBLCLK) showWindow(window);
            else if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU) showTrayMenu(window);
            return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

std::vector<std::string> commandLine() {
    int count = 0;
    LPWSTR* wide = CommandLineToArgvW(GetCommandLineW(), &count);
    std::vector<std::string> arguments;
    for (int i = 1; i < count; i++) arguments.push_back(toUtf8(wide[i]));
    LocalFree(wide);
    return arguments;
}

}  // namespace

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int) {
    bool startHidden = false;
    std::string document = defaultDocumentPath();
    std::string selfTestReport;
    const std::vector<std::string> arguments = commandLine();
    for (size_t i = 0; i < arguments.size(); i++) {
        const std::string& argument = arguments[i];
        const bool hasValue = i + 1 < arguments.size();
        if (argument == "--tray") {
            startHidden = true;
        } else if (argument == "--file" && hasValue) {
            document = arguments[++i];
        } else if (argument == "--selftest" && hasValue) {
            selfTestReport = arguments[++i];
        }
    }
    g_selfTesting = !selfTestReport.empty();

    // Two copies on the same graph would both feed the same devices. A second
    // one only brings the first to the front. (A copy started on a graph file
    // of its own, with --file, is a deliberate exception.)
    HANDLE mutex = nullptr;
    if (document == defaultDocumentPath()) {
        mutex = CreateMutexW(nullptr, TRUE, kInstanceMutex);
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            if (HWND existing = FindWindowW(kWindowClass, nullptr)) PostMessageW(existing, kShowMessage, 0, 0);
            return 0;
        }
    }

    // There is no console: what the engine reports goes to a file. A copy on a
    // graph file of its own writes next to that file, and leaves the usual
    // log to the usual copy.
    const std::string log = document == defaultDocumentPath() ? logFilePath() : document + ".log";
    _wfreopen(toWide(log).c_str(), L"w", stderr);

    ImGui_ImplWin32_EnableDpiAwareness();
    const float scale = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));

    WNDCLASSEXW windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_CLASSDC;
    windowClass.lpfnWndProc = windowProcedure;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = makeIcon(GetSystemMetrics(SM_CXICON));
    windowClass.hIconSm = makeIcon(GetSystemMetrics(SM_CXSMICON));
    windowClass.lpszClassName = kWindowClass;
    RegisterClassExW(&windowClass);

    // Roomy, if the screen allows.
    RECT workArea = {0, 0, 1280, 800};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    const int width = std::min((int)(1480 * scale), (int)((workArea.right - workArea.left) * 0.92));
    const int height = std::min((int)(860 * scale), (int)((workArea.bottom - workArea.top) * 0.92));
    HWND window = CreateWindowExW(0, kWindowClass, L"Wolfe", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, width,
                                  height, nullptr, nullptr, instance, nullptr);
    if (!window || !createGraphics(window)) {
        MessageBoxW(nullptr, L"Wolfe could not open its window (Direct3D 11 is not available).", L"Wolfe", MB_ICONERROR);
        return 1;
    }

    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g_trayIcon.cbSize = sizeof(g_trayIcon);
    g_trayIcon.hWnd = window;
    g_trayIcon.uID = 1;
    g_trayIcon.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_trayIcon.uCallbackMessage = kTrayMessage;
    g_trayIcon.hIcon = windowClass.hIconSm;
    lstrcpynW(g_trayIcon.szTip, L"Wolfe", ARRAYSIZE(g_trayIcon.szTip));
    Shell_NotifyIconW(NIM_ADD, &g_trayIcon);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImNodes::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // nothing of the layout is worth a file of its own
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;  // arrow keys in menus, Escape closes them
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.PopupRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
    style.FontSizeBase = 16.0f;
    if (!io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf")) io.Fonts->AddFontDefault();
    ImGui_ImplWin32_Init(window);
    ImGui_ImplDX11_Init(g_device, g_context);

    int exitCode = 0;
    {
        ComApartment com;
        Controller controller(document);
        g_controller = &controller;
        Editor editor(controller, scale);
        const std::string problems = controller.load();
        if (!problems.empty()) logLine("in %s:\n%s", document.c_str(), problems.c_str());
        // An empty canvas: someone new, most likely.
        if (!g_selfTesting && controller.nodes().empty()) editor.showWelcome();

        std::unique_ptr<SelfTest> selfTest;
        if (g_selfTesting) {
            selfTest = std::make_unique<SelfTest>(controller, selfTestReport);
            ShowWindow(window, SW_SHOWNOACTIVATE);  // without taking the keyboard away from the user
        } else if (!startHidden) {
            ShowWindow(window, SW_SHOWDEFAULT);
            UpdateWindow(window);
        }

        bool running = true;
        while (running) {
            // Nothing to draw while hidden. While shown and left alone, 20
            // frames a second are enough for the level meters; any input
            // wakes this up at once.
            const bool shown = IsWindowVisible(window) && !IsIconic(window);
            MsgWaitForMultipleObjects(0, nullptr, FALSE, selfTest ? 1 : shown ? 50 : 500, QS_ALLINPUT);
            MSG message;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                if (message.message == WM_QUIT) {
                    running = false;
                    exitCode = (int)message.wParam;
                }
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            if (!running) break;

            const double now = nowSeconds();
            controller.setWatched(IsWindowVisible(window) && !IsIconic(window));
            controller.update(now);
            if (!IsWindowVisible(window) || IsIconic(window)) continue;
            if (g_device && !g_target) {
                // The window changed size and nothing could be drawn on at the
                // new one: seen after the computer woke from sleep, when the
                // window stayed white for good with the device still reported
                // there. A new device and swap chain, as for a lost device.
                logLine("window: making the graphics device again, to have something to draw on");
                if (restartGraphics(window)) logLine("window: drawing again");
                else logLine("window: no graphics device to be had yet, trying again every second");
            }
            if (!g_device && now >= g_nextGraphicsTry) {
                // The last device was lost and no new one could be had then.
                if (createGraphics(window)) {
                    ImGui_ImplDX11_Init(g_device, g_context);
                    logLine("window: drawing again");
                } else {
                    destroyGraphics();
                    g_nextGraphicsTry = now + 1.0;
                }
            }
            if (!g_target) continue;

            if (selfTest && !selfTest->step()) {
                DestroyWindow(window);
                continue;
            }
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            editor.draw(now);
            ImGui::Render();
            const float background[4] = {0.09f, 0.10f, 0.12f, 1.0f};
            g_context->OMSetRenderTargets(1, &g_target, nullptr);
            g_context->ClearRenderTargetView(g_target, background);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            checkGraphics(window, g_swapChain->Present(1, 0));

            if (editor.exitRequested) {
                editor.exitRequested = false;
                if (userConfirmsExit(window)) DestroyWindow(window);
            }
            // Windows' file windows run here, between frames.
            if (editor.fileRequest == Editor::FileRequest::Export) {
                editor.fileRequest = Editor::FileRequest::None;
                const std::string path = chooseGraphFile(window, true);
                const std::string problem = path.empty() ? std::string() : controller.exportTo(path);
                if (!problem.empty()) {
                    MessageBoxW(window, toWide("The graph could not be exported:\n\n" + problem).c_str(), L"Wolfe", MB_OK | MB_ICONWARNING);
                }
            } else if (editor.fileRequest == Editor::FileRequest::Import) {
                editor.fileRequest = Editor::FileRequest::None;
                bool hasWolfeDevices = false;
                for (const Node& node : controller.nodes()) hasWolfeDevices |= node.isWolfeDevice();
                const wchar_t* warning =
                    hasWolfeDevices ? L"Importing replaces everything on the canvas. Wolfe's devices that are not in "
                                      L"the file disappear from Windows.\n\nGo on?"
                                    : L"Importing replaces everything on the canvas.\n\nGo on?";
                const bool goOn = controller.nodes().empty() ||
                                  MessageBoxW(window, warning, L"Wolfe", MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2) == IDOK;
                const std::string path = goOn ? chooseGraphFile(window, false) : std::string();
                if (!path.empty()) {
                    bool imported = false;
                    const std::string problems = controller.importFrom(path, &imported);
                    if (imported) editor.showAll();
                    if (!problems.empty()) {
                        const std::string text = imported ? "The graph was imported, except for this:\n\n" + problems
                                                          : "The graph could not be imported:\n\n" + problems;
                        MessageBoxW(window, toWide(text).c_str(), L"Wolfe", MB_OK | (imported ? MB_ICONINFORMATION : MB_ICONWARNING));
                    }
                }
            }
        }
        g_controller = nullptr;
    }  // the controller saves the graph and stops the engine here

    Shell_NotifyIconW(NIM_DELETE, &g_trayIcon);
    if (g_device) ImGui_ImplDX11_Shutdown();  // none while a lost device has not been replaced
    ImGui_ImplWin32_Shutdown();
    ImNodes::DestroyContext();
    ImGui::DestroyContext();
    destroyGraphics();
    if (mutex) CloseHandle(mutex);
    return exitCode;
}
