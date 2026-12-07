#pragma once
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <mutex>
#include <thread>
#include <atomic>
#include <functional>
#include <chrono>
#include <algorithm>
#include <cstring>

namespace clip_sync {

    namespace fs = std::filesystem;

    constexpr uint64_t kAutoClipMaxBytes = 200ULL * 1024ULL * 1024ULL; // 200 MB auto-sync silencioso
    constexpr size_t   kMaxClipTextBytes = 4ULL * 1024ULL * 1024ULL;   // 4 MB texto
    constexpr size_t   kMaxClipImgBytes  = 25ULL * 1024ULL * 1024ULL;  // 25 MB imagem DIB

    inline std::wstring Utf8ToWide(const std::string& s) {
        if (s.empty()) return L"";
        int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring w(len, 0);
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], len);
        return w;
    }

    inline std::string WideToUtf8(const std::wstring& w) {
        if (w.empty()) return "";
        int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        std::string s(len, 0);
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], len, nullptr, nullptr);
        return s;
    }

    inline uint64_t HashBytes(const uint8_t* data, size_t len, uint64_t seed = 14695981039346656037ULL) {
        uint64_t h = seed;
        for (size_t i = 0; i < len; ++i) {
            h ^= static_cast<uint64_t>(data[i]);
            h *= 1099511628211ULL;
        }
        return h;
    }

    inline uint64_t HashString(const std::string& s, uint64_t seed = 14695981039346656037ULL) {
        return HashBytes(reinterpret_cast<const uint8_t*>(s.data()), s.size(), seed);
    }

    inline fs::path GetStagingRoot() {
        wchar_t tmp[MAX_PATH] = {};
        DWORD n = GetTempPathW(MAX_PATH, tmp);
        fs::path root = (n > 0) ? (fs::path(tmp) / L"RemoteNoobClip") : fs::path(L"C:\\Temp\\RemoteNoobClip");
        std::error_code ec;
        fs::create_directories(root, ec);
        return root;
    }

    inline void CleanupOldStaging(int max_age_minutes = 120) {
        std::error_code ec;
        fs::path root = GetStagingRoot();
        auto now = fs::file_time_type::clock::now();
        for (const auto& it : fs::directory_iterator(root, ec)) {
            std::error_code ec2;
            auto wt = it.last_write_time(ec2);
            if (!ec2) {
                auto age = std::chrono::duration_cast<std::chrono::minutes>(now - wt).count();
                if (age > max_age_minutes) {
                    fs::remove_all(it.path(), ec2);
                }
            }
        }
    }

    enum class ClipKind { None, Files, Text, Image };

    struct ClipFileEntry {
        std::string full_path; // Caminho real no disco de origem
        std::string rel_path;  // Caminho relativo dentro do batch (ex: "MinhaPasta/sub/app.exe")
        bool is_dir = false;
        uint64_t size = 0;
    };

    struct ClipSnapshot {
        ClipKind kind = ClipKind::None;
        uint64_t hash = 0;
        std::string text;
        std::vector<uint8_t> image_dib;
        std::vector<std::string> root_names;
        std::vector<std::string> raw_paths;
        std::vector<ClipFileEntry> expanded_files;
        uint64_t total_bytes = 0;
    };

    inline bool ExpandPathsToEntries(const std::vector<std::string>& raw_paths,
                                     std::vector<std::string>& out_roots,
                                     std::vector<ClipFileEntry>& out_entries,
                                     uint64_t& out_total_bytes) {
        out_roots.clear();
        out_entries.clear();
        out_total_bytes = 0;

        for (const auto& rp : raw_paths) {
            fs::path p(Utf8ToWide(rp));
            std::error_code ec;
            if (!fs::exists(p, ec)) continue;

            std::string root_name = WideToUtf8(p.filename().wstring());
            if (root_name.empty()) continue;
            out_roots.push_back(root_name);

            if (fs::is_directory(p, ec)) {
                out_entries.push_back({ rp, root_name, true, 0 });
                for (const auto& it : fs::recursive_directory_iterator(p, fs::directory_options::skip_permission_denied, ec)) {
                    std::error_code ec2;
                    fs::path rel = fs::relative(it.path(), p.parent_path(), ec2);
                    if (ec2) continue;
                    std::string rel_utf8 = WideToUtf8(rel.generic_wstring());
                    if (it.is_directory(ec2)) {
                        out_entries.push_back({ WideToUtf8(it.path().wstring()), rel_utf8, true, 0 });
                    } else if (it.is_regular_file(ec2)) {
                        uint64_t sz = it.file_size(ec2);
                        if (ec2) sz = 0;
                        out_entries.push_back({ WideToUtf8(it.path().wstring()), rel_utf8, false, sz });
                        out_total_bytes += sz;
                    }
                    if (out_entries.size() > 10000) break;
                }
            } else if (fs::is_regular_file(p, ec)) {
                uint64_t sz = fs::file_size(p, ec);
                if (ec) sz = 0;
                out_entries.push_back({ rp, root_name, false, sz });
                out_total_bytes += sz;
            }
        }
        return !out_roots.empty();
    }

    inline bool OpenClipboardRetry(HWND owner, int attempts = 10) {
        for (int i = 0; i < attempts; ++i) {
            if (OpenClipboard(owner)) return true;
            Sleep(12);
        }
        return false;
    }

    // Le o conteudo atual do Clipboard do Windows (prioridade: CF_HDROP > CF_UNICODETEXT > CF_DIB)
    inline ClipSnapshot ReadLocalClipboard(HWND owner = NULL) {
        ClipSnapshot snap;
        if (!OpenClipboardRetry(owner)) return snap;

        if (IsClipboardFormatAvailable(CF_HDROP)) {
            HANDLE hData = GetClipboardData(CF_HDROP);
            if (hData) {
                HDROP hDrop = static_cast<HDROP>(GlobalLock(hData));
                if (hDrop) {
                    UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                    for (UINT i = 0; i < count && i < 2000; ++i) {
                        UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                        if (len > 0) {
                            std::wstring wpath(len, L'\0');
                            DragQueryFileW(hDrop, i, &wpath[0], len + 1);
                            snap.raw_paths.push_back(WideToUtf8(wpath));
                        }
                    }
                    GlobalUnlock(hData);
                }
            }
            CloseClipboard();

            if (!snap.raw_paths.empty() &&
                ExpandPathsToEntries(snap.raw_paths, snap.root_names, snap.expanded_files, snap.total_bytes)) {
                snap.kind = ClipKind::Files;
                uint64_t h = 14695981039346656037ULL;
                for (const auto& e : snap.expanded_files) {
                    h = HashString(e.rel_path, h);
                    h = HashBytes(reinterpret_cast<const uint8_t*>(&e.size), sizeof(e.size), h);
                }
                snap.hash = h;
            }
            return snap;
        }

        if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
            HANDLE hData = GetClipboardData(CF_UNICODETEXT);
            if (hData) {
                const wchar_t* wptr = static_cast<const wchar_t*>(GlobalLock(hData));
                if (wptr) {
                    size_t wlen = wcsnlen(wptr, kMaxClipTextBytes / 2);
                    std::wstring ws(wptr, wlen);
                    snap.text = WideToUtf8(ws);
                    GlobalUnlock(hData);
                }
            }
            CloseClipboard();
            if (!snap.text.empty() && snap.text.size() <= kMaxClipTextBytes) {
                snap.kind = ClipKind::Text;
                snap.hash = HashString(snap.text);
            }
            return snap;
        }

        if (IsClipboardFormatAvailable(CF_DIB)) {
            HANDLE hData = GetClipboardData(CF_DIB);
            if (hData) {
                SIZE_T sz = GlobalSize(hData);
                if (sz > sizeof(BITMAPINFOHEADER) && sz <= kMaxClipImgBytes) {
                    const uint8_t* ptr = static_cast<const uint8_t*>(GlobalLock(hData));
                    if (ptr) {
                        snap.image_dib.assign(ptr, ptr + sz);
                        GlobalUnlock(hData);
                    }
                }
            }
            CloseClipboard();
            if (!snap.image_dib.empty()) {
                snap.kind = ClipKind::Image;
                snap.hash = HashBytes(snap.image_dib.data(), snap.image_dib.size());
            }
            return snap;
        }

        CloseClipboard();
        return snap;
    }

    inline bool WriteTextToClipboard(const std::string& utf8_text, HWND owner = NULL) {
        std::wstring w = Utf8ToWide(utf8_text);
        size_t bytes = (w.size() + 1) * sizeof(wchar_t);
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (!hMem) return false;
        void* dst = GlobalLock(hMem);
        if (!dst) { GlobalFree(hMem); return false; }
        std::memcpy(dst, w.c_str(), bytes);
        GlobalUnlock(hMem);

        if (!OpenClipboardRetry(owner)) {
            GlobalFree(hMem);
            return false;
        }
        EmptyClipboard();
        if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
            CloseClipboard();
            GlobalFree(hMem);
            return false;
        }
        CloseClipboard();
        return true;
    }

    inline bool WriteDibImageToClipboard(const std::vector<uint8_t>& dib, HWND owner = NULL) {
        if (dib.size() <= sizeof(BITMAPINFOHEADER)) return false;
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, dib.size());
        if (!hMem) return false;
        void* dst = GlobalLock(hMem);
        if (!dst) { GlobalFree(hMem); return false; }
        std::memcpy(dst, dib.data(), dib.size());
        GlobalUnlock(hMem);

        if (!OpenClipboardRetry(owner)) {
            GlobalFree(hMem);
            return false;
        }
        EmptyClipboard();
        if (!SetClipboardData(CF_DIB, hMem)) {
            CloseClipboard();
            GlobalFree(hMem);
            return false;
        }
        CloseClipboard();
        return true;
    }

    // Grava lista de arquivos/pastas reais no Clipboard do Windows como CF_HDROP (pronto para Ctrl+V!)
    inline bool WriteFilesToClipboard(const std::vector<std::wstring>& full_paths, HWND owner = NULL) {
        if (full_paths.empty()) return false;

        size_t chars_total = 1; // terminador duplo final
        for (const auto& p : full_paths) chars_total += p.size() + 1;
        size_t bytes = sizeof(DROPFILES) + chars_total * sizeof(wchar_t);

        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
        if (!hMem) return false;
        uint8_t* base = static_cast<uint8_t*>(GlobalLock(hMem));
        if (!base) { GlobalFree(hMem); return false; }

        auto* df = reinterpret_cast<DROPFILES*>(base);
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;

        wchar_t* cur = reinterpret_cast<wchar_t*>(base + sizeof(DROPFILES));
        for (const auto& p : full_paths) {
            std::memcpy(cur, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
            cur += p.size() + 1;
        }
        *cur = L'\0';
        GlobalUnlock(hMem);

        // Tambem grava Preferred DropEffect = DROPEFFECT_COPY (1) para garantir copia limpa no Explorer
        HGLOBAL hEff = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
        if (hEff) {
            DWORD* pe = static_cast<DWORD*>(GlobalLock(hEff));
            if (pe) { *pe = DROPEFFECT_COPY; GlobalUnlock(hEff); }
        }
        static UINT cfDropEffect = RegisterClipboardFormatW(L"Preferred DropEffect");

        if (!OpenClipboardRetry(owner)) {
            GlobalFree(hMem);
            if (hEff) GlobalFree(hEff);
            return false;
        }
        EmptyClipboard();
        bool ok = (SetClipboardData(CF_HDROP, hMem) != NULL);
        if (!ok) {
            GlobalFree(hMem);
        }
        if (ok && hEff && cfDropEffect) {
            if (!SetClipboardData(cfDropEffect, hEff)) GlobalFree(hEff);
        } else if (hEff) {
            GlobalFree(hEff);
        }
        CloseClipboard();
        return ok;
    }

    // Listener silencioso de Clipboard para o Host (Message-Only Window 100% invisivel, 0 foco roubado)
    class SilentClipboardMonitor {
    public:
        ~SilentClipboardMonitor() { Stop(); }

        void Start(std::function<void()> on_change) {
            Stop();
            m_on_change = std::move(on_change);
            m_running = true;
            m_thread = std::thread([this]() { ThreadMain(); });
        }

        void Stop() {
            m_running = false;
            HWND h = m_hwnd.load();
            if (h) PostMessageW(h, WM_CLOSE, 0, 0);
            if (m_thread.joinable()) m_thread.join();
            m_hwnd = nullptr;
        }

    private:
        static LRESULT CALLBACK MsgWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
            auto* self = reinterpret_cast<SilentClipboardMonitor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (msg == WM_CREATE) {
                auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
                self = reinterpret_cast<SilentClipboardMonitor*>(cs->lpCreateParams);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
                AddClipboardFormatListener(hwnd);
                return 0;
            }
            if (msg == WM_CLIPBOARDUPDATE) {
                if (self && self->m_on_change) self->m_on_change();
                return 0;
            }
            if (msg == WM_CLOSE) {
                RemoveClipboardFormatListener(hwnd);
                DestroyWindow(hwnd);
                return 0;
            }
            if (msg == WM_DESTROY) {
                PostQuitMessage(0);
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }

        void ThreadMain() {
            WNDCLASSW wc = {};
            wc.lpfnWndProc = MsgWndProc;
            wc.hInstance = GetModuleHandleW(NULL);
            wc.lpszClassName = L"RemoteNoobSilentClipMon";
            RegisterClassW(&wc);

            HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0,
                                        HWND_MESSAGE, NULL, wc.hInstance, this);
            m_hwnd = hwnd;
            if (!hwnd) return;

            MSG msg;
            while (m_running && GetMessageW(&msg, NULL, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            m_hwnd = nullptr;
        }

        std::atomic<bool> m_running{ false };
        std::atomic<HWND> m_hwnd{ nullptr };
        std::thread m_thread;
        std::function<void()> m_on_change;
    };

} // namespace clip_sync
