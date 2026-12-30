// Native host for the Blood calculator. It carries the Blood bridge and the page inside
// the .exe, serves them on a free loopback port and shows the page in a WebView2 window.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <shellapi.h>
#include <wrl.h>
#include <WebView2.h>

#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "resource.h"

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kTitle[] = L"Calculator (parody)";
constexpr size_t kMaxHeader = 16 * 1024;
constexpr size_t kMaxBody = 4096;

void Fail(const std::wstring& message) {
    MessageBoxW(nullptr, message.c_str(), kTitle, MB_ICONERROR | MB_OK);
}

std::string Resource(int id) {
    HRSRC found = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    if (!found) return {};
    HGLOBAL loaded = LoadResource(nullptr, found);
    return std::string(static_cast<const char*>(LockResource(loaded)), SizeofResource(nullptr, found));
}

std::wstring DataDirectory() {
    PWSTR base = nullptr;
    std::wstring path;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) {
        path = std::wstring(base) + L"\\BloodCalculator";
        CreateDirectoryW(path.c_str(), nullptr);
    }
    CoTaskMemFree(base);
    return path;
}

bool FileMatches(const std::wstring& path, const std::string& bytes) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    std::string current(bytes.size() + 1, '\0');
    DWORD read = 0, total = 0;
    while (total < current.size() &&
           ReadFile(file, &current[total], static_cast<DWORD>(current.size() - total), &read, nullptr) && read) {
        total += read;
    }
    CloseHandle(file);
    return total == bytes.size() && current.compare(0, total, bytes) == 0;
}

// Writes beside the target and renames, so a second instance never sees half a file.
bool Extract(const std::wstring& path, const std::string& bytes) {
    if (bytes.empty()) return false;
    if (FileMatches(path, bytes)) return true;
    const std::wstring partial = path + L"." + std::to_wstring(GetCurrentProcessId());
    HANDLE file = CreateFileW(partial.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                    written == bytes.size();
    CloseHandle(file);
    if (ok && MoveFileExW(partial.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    DeleteFileW(partial.c_str());
    return FileMatches(path, bytes);
}

std::wstring ExtractEngine() {
    const std::string bridge = Resource(IDR_BRIDGE);
    const std::string runtime = Resource(IDR_VCRUNTIME);
    // The folder is named after the content, so different builds do not overwrite each other.
    unsigned long long hash = 1469598103934665603ull;
    for (const std::string* part : {&bridge, &runtime}) {
        for (unsigned char byte : *part) hash = (hash ^ byte) * 1099511628211ull;
    }
    const std::wstring base = DataDirectory();
    if (base.empty()) return {};
    const std::wstring folder = base + L"\\engine-" + std::to_wstring(hash);
    CreateDirectoryW(folder.c_str(), nullptr);
    const std::wstring exe = folder + L"\\calc-bridge.exe";
    if (!Extract(exe, bridge) || !Extract(folder + L"\\vcruntime140.dll", runtime)) return {};
    return exe;
}

// The Blood bridge child process: one command line in, one JSON line out.
class Engine {
public:
    bool Start(const std::wstring& exe) {
        exe_ = exe;
        // Closing the last job handle, even through a crash of this process, kills the child.
        job_ = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!job_ || !SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof limits))
            return false;
        std::lock_guard<std::mutex> lock(mutex_);
        return Spawn();
    }

    bool Send(std::string command, std::string& reply) {
        for (char& c : command) {
            if (c == '\r' || c == '\n') c = ' ';
        }
        command += '\n';
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return false;
        // A trap (MIN / -1) ends the engine; the next command gets a fresh one.
        if (!process_ || WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) {
            if (!Spawn()) return false;
        }
        DWORD written = 0;
        if (!WriteFile(input_, command.data(), static_cast<DWORD>(command.size()), &written, nullptr) ||
            !ReadLine(reply)) {
            Release();
            return false;
        }
        return true;
    }

    // Does not take the lock: terminating the job is what unblocks a pending read.
    void Stop() {
        stopped_ = true;
        if (job_) TerminateJobObject(job_, 0);
        if (process_) WaitForSingleObject(process_, 2000);
    }

private:
    bool Spawn() {
        Release();
        SECURITY_ATTRIBUTES inherit = {sizeof inherit, nullptr, TRUE};
        HANDLE childIn = nullptr, childOut = nullptr;
        if (!CreatePipe(&childIn, &input_, &inherit, 0)) return false;
        if (!CreatePipe(&output_, &childOut, &inherit, 0)) {
            CloseHandle(childIn);
            return false;
        }
        SetHandleInformation(input_, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(output_, HANDLE_FLAG_INHERIT, 0);

        // Only the two pipe ends are inherited.
        HANDLE handles[] = {childIn, childOut};
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        std::vector<unsigned char> storage(size);
        auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        bool ok = InitializeProcThreadAttributeList(attributes, 1, 0, &size) &&
                  UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles,
                                            sizeof handles, nullptr, nullptr);
        STARTUPINFOEXW startup = {};
        startup.StartupInfo.cb = sizeof startup;
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = childIn;
        startup.StartupInfo.hStdOutput = childOut;
        startup.lpAttributeList = attributes;
        PROCESS_INFORMATION child = {};
        std::wstring commandLine = L"\"" + exe_ + L"\"";
        ok = ok && CreateProcessW(exe_.c_str(), &commandLine[0], nullptr, nullptr, TRUE,
                                  CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                                  nullptr, nullptr, &startup.StartupInfo, &child);
        CloseHandle(childIn);
        CloseHandle(childOut);
        if (!ok) return false;
        DeleteProcThreadAttributeList(attributes);
        if (!AssignProcessToJobObject(job_, child.hProcess)) {
            TerminateProcess(child.hProcess, 1);
            CloseHandle(child.hThread);
            CloseHandle(child.hProcess);
            return false;
        }
        ResumeThread(child.hThread);
        CloseHandle(child.hThread);
        process_ = child.hProcess;
        return true;
    }

    bool ReadLine(std::string& line) {
        while (true) {
            const size_t end = pending_.find('\n');
            if (end != std::string::npos) {
                line = pending_.substr(0, end);
                pending_.erase(0, end + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                return true;
            }
            char buffer[4096];
            DWORD read = 0;
            if (!ReadFile(output_, buffer, sizeof buffer, &read, nullptr) || !read) return false;
            pending_.append(buffer, read);
        }
    }

    void Release() {
        if (process_) {
            TerminateProcess(process_, 0);
            CloseHandle(process_);
        }
        if (input_) CloseHandle(input_);
        if (output_) CloseHandle(output_);
        process_ = input_ = output_ = nullptr;
        pending_.clear();
    }

    std::wstring exe_;
    std::string pending_;
    std::mutex mutex_;
    volatile bool stopped_ = false;
    HANDLE job_ = nullptr, process_ = nullptr, input_ = nullptr, output_ = nullptr;
};

// Loopback HTTP server: GET / returns the page, POST /api talks to the engine.
class Server {
public:
    Server(Engine& engine, std::string page, std::string token)
        : engine_(engine), page_(std::move(page)), token_(std::move(token)) {}

    // Binds port 0 so Windows picks a free one. Returns it, or 0 on failure.
    int Start() {
        WSADATA data;
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 0;
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == INVALID_SOCKET) return 0;
        BOOL exclusive = TRUE;
        setsockopt(listener_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
                   sizeof exclusive);
        sockaddr_in address = {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int length = sizeof address;
        if (bind(listener_, reinterpret_cast<sockaddr*>(&address), length) != 0 ||
            listen(listener_, SOMAXCONN) != 0 ||
            getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
            return 0;
        }
        port_ = ntohs(address.sin_port);
        std::thread([this] {
            while (true) {
                SOCKET client = accept(listener_, nullptr, nullptr);
                if (client == INVALID_SOCKET) break;
                // A thread each, so an idle preconnect cannot stall a key press.
                std::thread([this, client] { Serve(client); }).detach();
            }
        }).detach();
        return port_;
    }

private:
    static std::string Header(const std::string& head, const std::string& name) {
        size_t at = head.find("\r\n");
        while (at != std::string::npos) {
            at += 2;
            const size_t end = head.find("\r\n", at);
            if (end == std::string::npos) break;
            const size_t colon = head.find(':', at);
            if (colon < end && colon - at == name.size() &&
                _strnicmp(head.c_str() + at, name.c_str(), name.size()) == 0) {
                size_t value = colon + 1;
                while (value < end && head[value] == ' ') ++value;
                return head.substr(value, end - value);
            }
            at = end;
        }
        return {};
    }

    static void Respond(SOCKET client, const char* status, const char* type, const std::string& body) {
        const std::string message = std::string("HTTP/1.1 ") + status + "\r\nContent-Type: " + type +
                                    "; charset=utf-8\r\nContent-Length: " + std::to_string(body.size()) +
                                    "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n" + body;
        size_t sent = 0;
        while (sent < message.size()) {
            const int n = send(client, message.data() + sent, static_cast<int>(message.size() - sent), 0);
            if (n <= 0) break;
            sent += n;
        }
    }

    void Serve(SOCKET client) {
        const DWORD timeout = 10000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof timeout);
        Handle(client);
        shutdown(client, SD_SEND);
        closesocket(client);
    }

    void Handle(SOCKET client) {
        std::string request;
        char buffer[2048];
        size_t end;
        while ((end = request.find("\r\n\r\n")) == std::string::npos) {
            const int n = recv(client, buffer, sizeof buffer, 0);
            if (n <= 0 || request.size() + n > kMaxHeader) return;
            request.append(buffer, n);
        }
        const std::string head = request.substr(0, end + 2);
        std::string body = request.substr(end + 4);
        const std::string line = head.substr(0, head.find("\r\n"));

        // The Host check defeats DNS rebinding; the token keeps out other local processes.
        if (Header(head, "Host") != "127.0.0.1:" + std::to_string(port_) ||
            Header(head, "X-Calc-Token") != token_) {
            Respond(client, "403 Forbidden", "text/plain", "forbidden");
        } else if (line.rfind("GET / ", 0) == 0 || line.rfind("GET /index.html ", 0) == 0) {
            Respond(client, "200 OK", "text/html", page_);
        } else if (line.rfind("POST /api ", 0) == 0 && Header(head, "X-Calc") == "1") {
            const std::string declared = Header(head, "Content-Length");
            const unsigned long length = strtoul(declared.c_str(), nullptr, 10);
            if (declared.empty() || length > kMaxBody) {
                Respond(client, "413 Payload Too Large", "text/plain", "request too large");
                return;
            }
            while (body.size() < length) {
                const int n = recv(client, buffer, sizeof buffer, 0);
                if (n <= 0) return;
                body.append(buffer, n);
            }
            std::string reply;
            if (engine_.Send(body.substr(0, length), reply)) {
                Respond(client, "200 OK", "application/json", reply);
            } else {
                Respond(client, "500 Internal Server Error", "text/plain", "engine error");
            }
        } else {
            Respond(client, "404 Not Found", "text/plain", "not found");
        }
    }

    Engine& engine_;
    const std::string page_, token_;
    SOCKET listener_ = INVALID_SOCKET;
    int port_ = 0;
};

std::string NewToken() {
    unsigned char bytes[16];
    if (BCryptGenRandom(nullptr, bytes, sizeof bytes, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return {};
    std::string token;
    for (unsigned char byte : bytes) {
        token += "0123456789abcdef"[byte >> 4];
        token += "0123456789abcdef"[byte & 15];
    }
    return token;
}

ComPtr<ICoreWebView2Controller> g_controller;
ComPtr<ICoreWebView2> g_view;
std::wstring g_origin, g_token;

void FitView(HWND window) {
    if (!g_controller) return;
    RECT bounds;
    GetClientRect(window, &bounds);
    g_controller->put_Bounds(bounds);
}

void ViewFailed(HWND window, HRESULT result) {
    wchar_t code[16];
    swprintf_s(code, L"0x%08lX", static_cast<unsigned long>(result));
    Fail(std::wstring(L"WebView2 could not start (") + code +
         L").\nCheck that the Microsoft Edge WebView2 Runtime is installed.");
    DestroyWindow(window);
}

void ConfigureView(HWND window) {
    ComPtr<ICoreWebView2Settings> settings;
    if (SUCCEEDED(g_view->get_Settings(&settings))) {
        settings->put_AreDefaultContextMenusEnabled(FALSE);
        settings->put_AreDevToolsEnabled(FALSE);
        settings->put_IsStatusBarEnabled(FALSE);
    }
    EventRegistrationToken ignored;
    g_view->AddWebResourceRequestedFilter((g_origin + L"*").c_str(), COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    g_view->add_WebResourceRequested(
        Callback<ICoreWebView2WebResourceRequestedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
                ComPtr<ICoreWebView2WebResourceRequest> request;
                ComPtr<ICoreWebView2HttpRequestHeaders> headers;
                if (SUCCEEDED(args->get_Request(&request)) && SUCCEEDED(request->get_Headers(&headers)))
                    headers->SetHeader(L"X-Calc-Token", g_token.c_str());
                return S_OK;
            }).Get(),
        &ignored);
    // The window only ever shows the calculator.
    g_view->add_NavigationStarting(
        Callback<ICoreWebView2NavigationStartingEventHandler>(
            [](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                PWSTR uri = nullptr;
                if (FAILED(args->get_Uri(&uri)) || wcsncmp(uri, g_origin.c_str(), g_origin.size()) != 0)
                    args->put_Cancel(TRUE);
                CoTaskMemFree(uri);
                return S_OK;
            }).Get(),
        &ignored);
    g_view->add_NewWindowRequested(
        Callback<ICoreWebView2NewWindowRequestedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                args->put_Handled(TRUE);
                return S_OK;
            }).Get(),
        &ignored);
    FitView(window);
    g_view->Navigate(g_origin.c_str());
    g_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}

HRESULT CreateView(HWND window) {
    const std::wstring profile = DataDirectory() + L"\\WebView2";
    return CreateCoreWebView2EnvironmentWithOptions(
        nullptr, profile.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [window](HRESULT result, ICoreWebView2Environment* environment) -> HRESULT {
                if (FAILED(result)) {
                    ViewFailed(window, result);
                    return S_OK;
                }
                environment->CreateCoreWebView2Controller(
                    window,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [window](HRESULT created, ICoreWebView2Controller* controller) -> HRESULT {
                            if (!IsWindow(window)) return S_OK;
                            if (FAILED(created) || !controller ||
                                FAILED(controller->get_CoreWebView2(&g_view))) {
                                ViewFailed(window, created);
                                return S_OK;
                            }
                            g_controller = controller;
                            ConfigureView(window);
                            return S_OK;
                        }).Get());
                return S_OK;
            }).Get());
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
        case WM_SIZE:
            FitView(window);
            return 0;
        case WM_MOVE:
            if (g_controller) g_controller->NotifyParentWindowPositionChanged();
            return 0;
        case WM_SETFOCUS:
            if (g_controller) g_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
            return 0;
        case WM_DPICHANGED: {
            const RECT* next = reinterpret_cast<const RECT*>(lparam);
            SetWindowPos(window, nullptr, next->left, next->top, next->right - next->left,
                         next->bottom - next->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_DESTROY:
            if (g_controller) g_controller->Close();
            g_view.Reset();
            g_controller.Reset();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

HWND CreateMainWindow(HINSTANCE instance, int show) {
    WNDCLASSEXW type = {sizeof type};
    type.lpfnWndProc = WindowProc;
    type.hInstance = instance;
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    type.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    type.hbrBackground = CreateSolidBrush(RGB(15, 15, 20));
    type.lpszClassName = L"BloodCalculatorWindow";
    if (!RegisterClassExW(&type)) return nullptr;
    const UINT dpi = GetDpiForSystem();
    RECT size = {0, 0, MulDiv(670, dpi, 96), MulDiv(680, dpi, 96)};
    AdjustWindowRectExForDpi(&size, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
    HWND window = CreateWindowExW(0, type.lpszClassName, kTitle, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                  CW_USEDEFAULT, size.right - size.left, size.bottom - size.top, nullptr,
                                  nullptr, instance, nullptr);
    if (window) {
        ShowWindow(window, show);
        UpdateWindow(window);
    }
    return window;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    // Never destroyed: detached server threads may still hold them while the process exits.
    Engine* engine = new Engine();
    const std::wstring exe = ExtractEngine();
    if (exe.empty() || !engine->Start(exe)) {
        Fail(L"The Blood engine could not be started.");
        return 1;
    }
    const std::string token = NewToken();
    const std::string page = Resource(IDR_PAGE);
    Server* server = new Server(*engine, page, token);
    const int port = token.empty() || page.empty() ? 0 : server->Start();
    if (!port) {
        Fail(L"No local port could be opened for the calculator.");
        engine->Stop();
        return 1;
    }
    g_origin = L"http://127.0.0.1:" + std::to_wstring(port) + L"/";
    g_token.assign(token.begin(), token.end());

    HWND window = CreateMainWindow(instance, show);
    if (window) {
        const HRESULT result = CreateView(window);
        if (FAILED(result)) ViewFailed(window, result);
        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    engine->Stop();
    CoUninitialize();
    return window ? 0 : 1;
}
