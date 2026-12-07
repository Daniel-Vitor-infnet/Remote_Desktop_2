#pragma once
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <imgui.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <deque>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <chrono>
#include <algorithm>
#include <cstdio>
#include <nlohmann/json.hpp>
#include "../core/network/webrtc_pipeline.hpp"
#include "../core/clipboard_sync.hpp"

namespace admin_files {

    namespace fs = std::filesystem;
    using json = nlohmann::json;

    inline std::wstring Utf8ToWide(const std::string& s) { return clip_sync::Utf8ToWide(s); }
    inline std::string WideToUtf8(const std::wstring& w) { return clip_sync::WideToUtf8(w); }

    inline std::string FormatBytes(uint64_t bytes) {
        char buf[64];
        if (bytes >= 1024ULL * 1024ULL * 1024ULL)
            snprintf(buf, sizeof(buf), "%.2f GB", bytes / (1024.0 * 1024.0 * 1024.0));
        else if (bytes >= 1024ULL * 1024ULL)
            snprintf(buf, sizeof(buf), "%.2f MB", bytes / (1024.0 * 1024.0));
        else if (bytes >= 1024ULL)
            snprintf(buf, sizeof(buf), "%.1f KB", bytes / 1024.0);
        else
            snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
        return buf;
    }

    inline std::string FormatLocalFileTime(const fs::path& p) {
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) return "";
        FILETIME localFt = {};
        SYSTEMTIME st = {};
        if (FileTimeToLocalFileTime(&fad.ftLastWriteTime, &localFt) && FileTimeToSystemTime(&localFt, &st)) {
            char buf[32];
            snprintf(buf, sizeof(buf), "%02u/%02u/%04u %02u:%02u",
                     st.wDay, st.wMonth, st.wYear, st.wHour, st.wMinute);
            return buf;
        }
        return "";
    }

    inline std::string LowerStr(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    inline std::string DescribeType(bool is_dir, const std::string& ext) {
        if (is_dir) return "Pasta";
        if (ext == ".exe" || ext == ".msi" || ext == ".bat" || ext == ".cmd") return "Aplicativo";
        if (ext == ".zip" || ext == ".rar" || ext == ".7z" || ext == ".tar" || ext == ".gz") return "Compactado";
        if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp" || ext == ".webp" || ext == ".gif") return "Imagem";
        if (ext == ".mp4" || ext == ".mkv" || ext == ".avi" || ext == ".mov" || ext == ".mp3" || ext == ".wav") return "Midia";
        if (ext == ".pdf" || ext == ".doc" || ext == ".docx" || ext == ".txt" || ext == ".md" || ext == ".json" || ext == ".xml") return "Documento";
        if (ext.empty()) return "Arquivo";
        std::string u = ext.substr(1);
        std::transform(u.begin(), u.end(), u.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        return u;
    }

    inline void DrawFileIcon(ImDrawList* dl, ImVec2 pos, bool is_dir, const std::string& ext) {
        if (is_dir) {
            ImU32 colBack = IM_COL32(218, 155, 32, 255);
            ImU32 colFront = IM_COL32(246, 189, 58, 255);
            dl->AddRectFilled(ImVec2(pos.x + 1, pos.y + 2), ImVec2(pos.x + 8, pos.y + 6), colBack, 1.5f);
            dl->AddRectFilled(ImVec2(pos.x + 1, pos.y + 4), ImVec2(pos.x + 16, pos.y + 14), colFront, 2.0f);
            dl->AddLine(ImVec2(pos.x + 2, pos.y + 6), ImVec2(pos.x + 15, pos.y + 6), IM_COL32(255, 224, 130, 170), 1.0f);
            return;
        }
        ImU32 accent = IM_COL32(148, 163, 184, 255);
        if (ext == ".exe" || ext == ".msi" || ext == ".bat") accent = IM_COL32(59, 130, 246, 255);
        else if (ext == ".zip" || ext == ".rar" || ext == ".7z") accent = IM_COL32(168, 85, 247, 255);
        else if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp" || ext == ".bmp") accent = IM_COL32(34, 197, 94, 255);
        else if (ext == ".mp4" || ext == ".mkv" || ext == ".mp3" || ext == ".wav") accent = IM_COL32(236, 72, 153, 255);
        else if (ext == ".pdf") accent = IM_COL32(239, 68, 68, 255);

        dl->AddRectFilled(ImVec2(pos.x + 2, pos.y + 1), ImVec2(pos.x + 14, pos.y + 15), IM_COL32(34, 40, 54, 255), 2.0f);
        dl->AddRect(ImVec2(pos.x + 2, pos.y + 1), ImVec2(pos.x + 14, pos.y + 15), accent, 2.0f, 0, 1.4f);
        dl->AddRectFilled(ImVec2(pos.x + 4, pos.y + 9), ImVec2(pos.x + 12, pos.y + 13), accent, 1.0f);
    }

    struct FileItem {
        std::string name;
        std::string path;
        std::string mtime;
        std::string ext;
        bool is_dir = false;
        uint64_t size = 0;
    };

    struct ToastNotice {
        std::string text;
        bool is_error = false;
        bool is_info = false;
        std::chrono::steady_clock::time_point created;
    };

    struct LargeClipOffer {
        bool active = false;
        std::string clip_id;
        std::vector<std::string> roots;
        std::vector<std::string> paths;
        uint64_t total_bytes = 0;
        uint64_t hash = 0;
    };

    class AdminFileManager {
    public:
        bool visible = false;
        bool clip_sync_enabled = true;

        ~AdminFileManager() { ResetSession(); }

        void InitLocal() {
            wchar_t profile[MAX_PATH] = {};
            if (GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH) > 0) {
                fs::path base(profile);
                if (fs::exists(base / L"Desktop"))   m_local_shortcuts["Desktop"]   = WideToUtf8((base / L"Desktop").wstring());
                if (fs::exists(base / L"Downloads")) m_local_shortcuts["Downloads"] = WideToUtf8((base / L"Downloads").wstring());
                if (fs::exists(base / L"Documents")) m_local_shortcuts["Documents"] = WideToUtf8((base / L"Documents").wstring());
                m_local_path = m_local_shortcuts.count("Desktop") ? m_local_shortcuts["Desktop"] : WideToUtf8(base.wstring());
            } else {
                m_local_path = "C:\\";
            }

            m_local_drives.clear();
            wchar_t buf[512] = {};
            DWORD n = GetLogicalDriveStringsW(511, buf);
            for (const wchar_t* p = buf; p < buf + n && *p; p += wcslen(p) + 1) {
                m_local_drives.push_back(WideToUtf8(p));
            }
            RefreshLocal();
        }

        void StartSession() {
            ResetSession();
            clip_sync::CleanupOldStaging(120);
            auto snap = clip_sync::ReadLocalClipboard();
            m_last_synced_hash = snap.hash;

            m_ul_worker_running = true;
            m_cancel_tx = false;
            m_ul_worker = std::thread([this]() { UploadWorkerLoop(); });
        }

        void ResetSession() {
            m_cancel_tx = true;
            m_ul_worker_running = false;
            m_ul_cv.notify_all();
            m_ready_cv.notify_all();
            if (m_ul_worker.joinable()) m_ul_worker.join();
            {
                std::lock_guard<std::mutex> lock(m_ul_q_mutex);
                while (!m_ul_queue.empty()) m_ul_queue.pop();
            }
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_dl_file.is_open()) m_dl_file.close();
                m_rx_mode = RxMode::None;
                m_dl_active = false;
                m_ul_active = false;
                m_dl_queue.clear();
                m_dl_delete_roots_after.clear();
                m_remote_entries.clear();
                m_remote_drives.clear();
                m_remote_shortcuts.clear();
                m_remote_path.clear();
                m_remote_sel.clear();
                m_remote_anchor = -1;
                m_rx_img_buf.clear();
                m_rx_clip_roots.clear();
                m_large_offer = {};
            }
            visible = false;
        }

        void OpenAndRequestRemote() {
            visible = true;
            if (m_local_path.empty()) InitLocal();
            else RefreshLocal();

            if (webrtc_pipeline::IsFileChannelOpen()) {
                webrtc_pipeline::SendFileText(json({ {"cmd", "list_drives"} }).dump());
                std::string rpath;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    rpath = m_remote_path;
                }
                webrtc_pipeline::SendFileText(json({ {"cmd", "list_dir"}, {"path", rpath} }).dump());
            } else {
                AddToast("Canal de arquivos ainda conectando...", true);
            }
        }

        void AddToast(const std::string& msg, bool is_error = false, bool is_info = false) {
            std::lock_guard<std::mutex> lock(m_toast_mutex);
            m_toasts.push_back({ msg, is_error, is_info, std::chrono::steady_clock::now() });
            while (m_toasts.size() > 5) m_toasts.pop_front();
        }

        // Chamado pela janela Admin quando WM_CLIPBOARDUPDATE dispara durante sessao conectada
        void OnLocalClipboardChanged(HWND owner) {
            if (!clip_sync_enabled || !webrtc_pipeline::IsFileChannelOpen()) return;
            auto snap = clip_sync::ReadLocalClipboard(owner);
            if (snap.kind == clip_sync::ClipKind::None || snap.hash == 0) return;
            if (snap.hash == m_last_synced_hash.load()) return;
            m_last_synced_hash = snap.hash;

            if (snap.kind == clip_sync::ClipKind::Text) {
                webrtc_pipeline::SendFileText(json({
                    {"type", "clip_text"}, {"text", snap.text}, {"hash", snap.hash}
                }).dump());
            } else if (snap.kind == clip_sync::ClipKind::Image) {
                UploadTask t;
                t.kind = UploadTaskKind::ClipImage;
                t.clip_snap = std::move(snap);
                EnqueueUploadTask(std::move(t));
            } else if (snap.kind == clip_sync::ClipKind::Files) {
                if (snap.total_bytes <= clip_sync::kAutoClipMaxBytes) {
                    std::string sum = (snap.root_names.size() == 1)
                        ? snap.root_names[0]
                        : (std::to_string(snap.root_names.size()) + " itens");
                    AddToast("Sincronizando para Ctrl+V remoto: " + sum + " (" + FormatBytes(snap.total_bytes) + ")", false, true);
                    UploadTask t;
                    t.kind = UploadTaskKind::ClipFiles;
                    t.clip_snap = std::move(snap);
                    EnqueueUploadTask(std::move(t));
                } else {
                    AddToast("Copia local > 200 MB (" + FormatBytes(snap.total_bytes) + "). Use o Explorador de Arquivos para enviar.", false, true);
                }
            }
        }

        // Chamado quando o usuario arrasta arquivos/pastas do Explorer para a janela do Admin (WM_DROPFILES)
        void OnLocalFilesDropped(const std::vector<std::string>& dropped_paths) {
            if (dropped_paths.empty() || !webrtc_pipeline::IsFileChannelOpen()) return;
            std::string rpath;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                rpath = m_remote_path;
            }
            if (rpath.empty()) {
                OpenAndRequestRemote();
                AddToast("Abra uma pasta remota antes de soltar arquivos.", true);
                return;
            }
            EnqueueExplorerUpload(dropped_paths, rpath, false);
        }

        // ================= CALLBACKS DO FILE_CHANNEL =================
        void OnRemoteText(const std::string& msg_str) {
            try {
                json msg = json::parse(msg_str);
                std::string tipo = msg.value("type", "");

                if (tipo == "drives_list") {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_remote_drives.clear();
                    if (msg.contains("drives") && msg["drives"].is_array()) {
                        for (const auto& d : msg["drives"]) m_remote_drives.push_back(d.get<std::string>());
                    }
                    m_remote_shortcuts.clear();
                    if (msg.contains("shortcuts") && msg["shortcuts"].is_object()) {
                        for (auto it = msg["shortcuts"].begin(); it != msg["shortcuts"].end(); ++it) {
                            m_remote_shortcuts[it.key()] = it.value().get<std::string>();
                        }
                    }
                } else if (tipo == "dir_list") {
                    std::vector<FileItem> list;
                    if (msg.contains("entries") && msg["entries"].is_array()) {
                        for (const auto& e : msg["entries"]) {
                            FileItem it;
                            it.name = e.value("name", "");
                            it.path = e.value("path", "");
                            it.is_dir = e.value("is_dir", false);
                            it.size = e.value("size", uint64_t(0));
                            it.mtime = e.value("mtime", "");
                            it.ext = e.value("ext", "");
                            list.push_back(std::move(it));
                        }
                    }
                    std::string err = msg.value("error", "");
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_remote_path = msg.value("path", m_remote_path);
                        m_remote_entries = std::move(list);
                        m_remote_sel.clear();
                        m_remote_anchor = -1;
                        SortEntries(m_remote_entries, m_remote_sort_col, m_remote_sort_asc);
                    }
                    if (!err.empty()) AddToast("Aviso remoto: " + err, true);
                } else if (tipo == "tree_list") {
                    bool del_after = msg.value("delete_after", false);
                    std::vector<DlQueueItem> items;
                    std::vector<std::string> root_paths;
                    if (msg.contains("root_paths") && msg["root_paths"].is_array()) {
                        for (const auto& rp : msg["root_paths"]) root_paths.push_back(rp.get<std::string>());
                    }
                    std::string local_base;
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        local_base = m_local_path;
                    }
                    if (msg.contains("items") && msg["items"].is_array()) {
                        for (const auto& it : msg["items"]) {
                            bool is_dir = it.value("is_dir", false);
                            std::string rel = it.value("rel_path", "");
                            std::string full = it.value("full_path", "");
                            uint64_t sz = it.value("size", uint64_t(0));
                            if (is_dir) {
                                std::error_code ec;
                                fs::create_directories(fs::path(Utf8ToWide(local_base)) / fs::path(Utf8ToWide(rel)), ec);
                            } else if (!full.empty()) {
                                items.push_back({ full, rel, local_base, sz, del_after });
                            }
                        }
                    }
                    if (items.empty()) {
                        RefreshLocal();
                        if (del_after && !root_paths.empty()) {
                            webrtc_pipeline::SendFileText(json({ {"cmd", "delete"}, {"paths", root_paths} }).dump());
                        }
                        AddToast("Pasta(s) vazia(s) copiada(s) com sucesso.");
                        return;
                    }
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        for (auto& d : items) m_dl_queue.push_back(std::move(d));
                        if (del_after) {
                            for (auto& rp : root_paths) m_dl_delete_roots_after.push_back(std::move(rp));
                        }
                        m_dl_batch_total = m_dl_queue.size();
                        m_dl_batch_done = 0;
                        m_dl_batch_start = std::chrono::steady_clock::now();
                        m_dl_batch_bytes_done = 0;
                    }
                    TriggerNextQueuedDownload();
                } else if (tipo == "op_result") {
                    std::string op = msg.value("op", "");
                    bool ok = msg.value("ok", false);
                    std::string err = msg.value("error", "");
                    std::string req_id = msg.value("req_id", "");
                    if (req_id.rfind("silent_", 0) != 0) {
                        if (ok) {
                            AddToast("Operacao remota (" + op + ") concluida.");
                            RequestRemoteDir();
                        } else {
                            AddToast("Falha em " + op + ": " + err, true);
                        }
                    }
                } else if (tipo == "upload_ready") {
                    {
                        std::lock_guard<std::mutex> lock(m_ready_mutex);
                        m_upload_ready_state = msg.value("ok", false) ? 1 : -1;
                        m_upload_ready_err = msg.value("error", "");
                    }
                    m_ready_cv.notify_all();
                } else if (tipo == "upload_done") {
                    {
                        std::lock_guard<std::mutex> lock(m_ready_mutex);
                        m_upload_done_state = msg.value("ok", false) ? 1 : -1;
                    }
                    m_ready_cv.notify_all();
                } else if (tipo == "download_begin") {
                    bool ok = msg.value("ok", false);
                    if (!ok) {
                        AddToast("Falha ao baixar: " + msg.value("error", ""), true);
                        AdvanceDownloadQueue(false);
                        return;
                    }
                    std::string name = msg.value("name", "arquivo.bin");
                    std::string rel = msg.value("rel_path", "");
                    uint64_t sz = msg.value("size", uint64_t(0));
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_dl_file.is_open()) m_dl_file.close();
                    fs::path dst = rel.empty()
                        ? (fs::path(Utf8ToWide(m_local_path)) / fs::path(Utf8ToWide(name)))
                        : (fs::path(Utf8ToWide(m_dl_cur_local_base.empty() ? m_local_path : m_dl_cur_local_base)) / fs::path(Utf8ToWide(rel)));
                    std::error_code ec;
                    if (dst.has_parent_path()) fs::create_directories(dst.parent_path(), ec);
                    m_dl_file.open(dst, std::ios::binary | std::ios::trunc);
                    m_rx_mode = m_dl_file.is_open() ? RxMode::ExplorerDownload : RxMode::None;
                    m_dl_active = m_dl_file.is_open();
                    m_dl_filename = rel.empty() ? name : rel;
                    m_dl_expected = sz;
                    m_dl_received = 0;
                    m_dl_file_start = std::chrono::steady_clock::now();
                    if (!m_dl_active) AddToast("Erro ao criar arquivo local: " + name, true);
                } else if (tipo == "download_end") {
                    bool ok = msg.value("ok", false);
                    bool moved = msg.value("deleted_source", false);
                    std::string fname;
                    uint64_t got = 0;
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        if (m_dl_file.is_open()) { m_dl_file.flush(); m_dl_file.close(); }
                        m_rx_mode = RxMode::None;
                        m_dl_active = false;
                        fname = m_dl_filename;
                        got = m_dl_received;
                        m_dl_batch_bytes_done += got;
                    }
                    AdvanceDownloadQueue(ok, moved, fname, got);
                }
                // ================= CLIPBOARD UNIVERSAL SILENCIOSO (Host -> Admin) =================
                else if (tipo == "clip_text") {
                    if (!clip_sync_enabled) return;
                    std::string txt = msg.value("text", "");
                    uint64_t h = msg.value("hash", uint64_t(0));
                    if (!txt.empty()) {
                        m_last_synced_hash = h ? h : clip_sync::HashString(txt);
                        if (clip_sync::WriteTextToClipboard(txt)) {
                            std::string preview = txt.substr(0, std::min<size_t>(36, txt.size()));
                            for (char& ch : preview) if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
                            if (txt.size() > 36) preview += "...";
                            AddToast("Ctrl+V pronto (texto remoto): \"" + preview + "\"");
                        }
                    }
                } else if (tipo == "clip_img_begin") {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_dl_file.is_open()) m_dl_file.close();
                    m_rx_mode = RxMode::ClipImage;
                    m_rx_img_buf.clear();
                    m_rx_img_buf.reserve(std::min<size_t>(msg.value("size", size_t(0)), clip_sync::kMaxClipImgBytes));
                    m_rx_clip_hash = msg.value("hash", uint64_t(0));
                } else if (tipo == "clip_img_end") {
                    std::vector<uint8_t> img;
                    uint64_t h = 0;
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        if (m_rx_mode == RxMode::ClipImage) img.swap(m_rx_img_buf);
                        h = m_rx_clip_hash;
                        m_rx_mode = RxMode::None;
                    }
                    if (clip_sync_enabled && msg.value("ok", false) && !img.empty()) {
                        m_last_synced_hash = h ? h : clip_sync::HashBytes(img.data(), img.size());
                        if (clip_sync::WriteDibImageToClipboard(img)) {
                            AddToast("Ctrl+V pronto: Imagem copiada do PC remoto (" + FormatBytes(img.size()) + ")");
                        }
                    }
                } else if (tipo == "clip_batch_begin") {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_dl_file.is_open()) m_dl_file.close();
                    m_rx_mode = RxMode::ClipBatch;
                    m_rx_clip_id = msg.value("clip_id", "");
                    m_rx_clip_hash = msg.value("hash", uint64_t(0));
                    m_rx_clip_total_bytes = msg.value("total_bytes", uint64_t(0));
                    m_rx_clip_got_bytes = 0;
                    m_rx_clip_roots.clear();
                    if (msg.contains("roots") && msg["roots"].is_array()) {
                        for (const auto& r : msg["roots"]) m_rx_clip_roots.push_back(r.get<std::string>());
                    }
                    m_rx_clip_dir = clip_sync::GetStagingRoot() / Utf8ToWide("in_" + m_rx_clip_id);
                    std::error_code ec;
                    fs::create_directories(m_rx_clip_dir, ec);
                    m_clip_rx_active = true;
                    m_clip_rx_start = std::chrono::steady_clock::now();
                } else if (tipo == "clip_mkdir") {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_rx_mode == RxMode::ClipBatch) {
                        std::string rel = msg.value("rel_path", "");
                        if (!rel.empty()) {
                            std::error_code ec;
                            fs::create_directories(m_rx_clip_dir / fs::path(Utf8ToWide(rel)), ec);
                        }
                    }
                } else if (tipo == "clip_file_begin") {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_rx_mode == RxMode::ClipBatch) {
                        if (m_dl_file.is_open()) m_dl_file.close();
                        std::string rel = msg.value("rel_path", "");
                        fs::path dst = m_rx_clip_dir / fs::path(Utf8ToWide(rel));
                        std::error_code ec;
                        if (dst.has_parent_path()) fs::create_directories(dst.parent_path(), ec);
                        m_dl_file.open(dst, std::ios::binary | std::ios::trunc);
                        m_rx_clip_cur_name = rel;
                    }
                } else if (tipo == "clip_file_end") {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_dl_file.is_open()) { m_dl_file.flush(); m_dl_file.close(); }
                } else if (tipo == "clip_batch_end") {
                    std::vector<std::wstring> root_fulls;
                    std::vector<std::string> roots_copy;
                    uint64_t h = 0, total_b = 0;
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        if (m_dl_file.is_open()) { m_dl_file.flush(); m_dl_file.close(); }
                        if (m_rx_mode == RxMode::ClipBatch) {
                            roots_copy = m_rx_clip_roots;
                            h = m_rx_clip_hash;
                            total_b = m_rx_clip_got_bytes > 0 ? m_rx_clip_got_bytes : m_rx_clip_total_bytes;
                            for (const auto& r : m_rx_clip_roots) {
                                fs::path fp = m_rx_clip_dir / fs::path(Utf8ToWide(r));
                                std::error_code ec;
                                if (fs::exists(fp, ec)) root_fulls.push_back(fp.wstring());
                            }
                        }
                        m_rx_mode = RxMode::None;
                        m_clip_rx_active = false;
                    }
                    if (clip_sync_enabled && msg.value("ok", false) && !root_fulls.empty()) {
                        m_last_synced_hash = h;
                        if (clip_sync::WriteFilesToClipboard(root_fulls)) {
                            std::string label = (roots_copy.size() == 1)
                                ? roots_copy[0]
                                : (std::to_string(roots_copy.size()) + " itens (" + roots_copy[0] + "...)");
                            AddToast("Ctrl+V pronto no seu PC: " + label + " (" + FormatBytes(total_b) + ")");
                        } else {
                            AddToast("Arquivos recebidos, mas falha ao gravar Clipboard local.", true);
                        }
                    }
                } else if (tipo == "clip_large_offer") {
                    if (!clip_sync_enabled) return;
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_large_offer.active = true;
                    m_large_offer.clip_id = msg.value("clip_id", "");
                    m_large_offer.total_bytes = msg.value("total_bytes", uint64_t(0));
                    m_large_offer.hash = msg.value("hash", uint64_t(0));
                    m_large_offer.roots.clear();
                    m_large_offer.paths.clear();
                    if (msg.contains("roots") && msg["roots"].is_array()) {
                        for (const auto& r : msg["roots"]) m_large_offer.roots.push_back(r.get<std::string>());
                    }
                    if (msg.contains("paths") && msg["paths"].is_array()) {
                        for (const auto& p : msg["paths"]) m_large_offer.paths.push_back(p.get<std::string>());
                    }
                } else if (tipo == "clip_applied_ack") {
                    std::string kind = msg.value("kind", "");
                    uint64_t b = msg.value("bytes", uint64_t(0));
                    if (kind == "files") {
                        AddToast("Ctrl+V pronto no PC remoto: " + msg.value("summary", "arquivos") + " (" + FormatBytes(b) + ")");
                    } else if (kind == "image") {
                        AddToast("Ctrl+V pronto no PC remoto: Imagem (" + FormatBytes(b) + ")");
                    }
                }
            } catch (...) {}
        }

        void OnRemoteBinary(const uint8_t* data, size_t size) {
            if (!data || size == 0) return;
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_rx_mode == RxMode::ExplorerDownload && m_dl_file.is_open()) {
                m_dl_file.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
                m_dl_received += size;
            } else if (m_rx_mode == RxMode::ClipBatch && m_dl_file.is_open()) {
                m_dl_file.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
                m_rx_clip_got_bytes += size;
            } else if (m_rx_mode == RxMode::ClipImage) {
                if (m_rx_img_buf.size() + size <= clip_sync::kMaxClipImgBytes) {
                    m_rx_img_buf.insert(m_rx_img_buf.end(), data, data + size);
                }
            }
        }

        // ================= TOASTS + STATUS CLIPBOARD (APENAS NO PAINEL ADMIN!) =================
        void DrawToasts(float winW, float winH) {
            float y = winH - 20.0f;

            // 1) Card interativo se o PC remoto copiou algo > 200 MB
            LargeClipOffer offerCopy;
            bool clipRx = false;
            std::string clipRxName;
            uint64_t clipRxGot = 0, clipRxTot = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                offerCopy = m_large_offer;
                clipRx = m_clip_rx_active;
                clipRxName = m_rx_clip_cur_name;
                clipRxGot = m_rx_clip_got_bytes;
                clipRxTot = m_rx_clip_total_bytes;
            }

            if (clipRx && !visible) {
                float boxW = 390.0f, boxH = 54.0f;
                y -= boxH;
                ImGui::SetNextWindowPos(ImVec2(winW - boxW - 18.0f, y));
                ImGui::SetNextWindowSize(ImVec2(boxW, boxH));
                ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.09f, 0.14f, 0.24f, 0.96f));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 9.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 8));
                ImGui::Begin("##ClipRxBar", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing);
                float frac = (clipRxTot > 0) ? std::clamp(static_cast<float>(clipRxGot) / static_cast<float>(clipRxTot), 0.0f, 1.0f) : 0.0f;
                ImGui::Text("Copiando do remoto p/ Ctrl+V: %s", clipRxName.c_str());
                ImGui::ProgressBar(frac, ImVec2(-1, 14.0f));
                ImGui::End();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor();
                y -= 8.0f;
            }

            if (offerCopy.active) {
                float boxW = 430.0f, boxH = 74.0f;
                y -= boxH;
                ImGui::SetNextWindowPos(ImVec2(winW - boxW - 18.0f, y));
                ImGui::SetNextWindowSize(ImVec2(boxW, boxH));
                ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.11f, 0.14f, 0.22f, 0.97f));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 9.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 9));
                ImGui::Begin("##LargeClipOffer", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing);
                std::string lbl = offerCopy.roots.empty() ? "arquivos" : offerCopy.roots[0];
                ImGui::TextColored(ImVec4(1.0f, 0.80f, 0.30f, 1.0f), "PC remoto copiou %s (%s)", lbl.c_str(), FormatBytes(offerCopy.total_bytes).c_str());
                if (ImGui::Button("Baixar p/ Ctrl+V", ImVec2(150, 26))) {
                    webrtc_pipeline::SendFileText(json({
                        {"cmd", "clip_accept_large"}, {"paths", offerCopy.paths}, {"hash", offerCopy.hash}
                    }).dump());
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_large_offer.active = false;
                }
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.22f, 0.24f, 0.30f, 1.0f));
                if (ImGui::Button("Ignorar", ImVec2(80, 26))) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_large_offer.active = false;
                }
                ImGui::PopStyleColor();
                ImGui::End();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor();
                y -= 8.0f;
            }

            std::vector<ToastNotice> active;
            auto now = std::chrono::steady_clock::now();
            {
                std::lock_guard<std::mutex> lock(m_toast_mutex);
                while (!m_toasts.empty() &&
                       std::chrono::duration_cast<std::chrono::milliseconds>(now - m_toasts.front().created).count() > 4800) {
                    m_toasts.pop_front();
                }
                active.assign(m_toasts.begin(), m_toasts.end());
            }
            if (active.empty()) return;

            for (int i = static_cast<int>(active.size()) - 1; i >= 0; --i) {
                const auto& t = active[i];
                ImVec2 txtSz = ImGui::CalcTextSize(t.text.c_str());
                float boxW = std::min(560.0f, txtSz.x + 34.0f);
                float boxH = 38.0f;
                y -= boxH;

                ImGui::SetNextWindowPos(ImVec2(winW - boxW - 18.0f, y));
                ImGui::SetNextWindowSize(ImVec2(boxW, boxH));
                ImVec4 bg = t.is_error ? ImVec4(0.56f, 0.14f, 0.16f, 0.95f)
                          : (t.is_info ? ImVec4(0.11f, 0.28f, 0.48f, 0.95f)
                                       : ImVec4(0.09f, 0.38f, 0.24f, 0.95f));
                ImGui::PushStyleColor(ImGuiCol_WindowBg, bg);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 9.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14, 9));

                char id[32];
                snprintf(id, sizeof(id), "##Toast%d", i);
                ImGui::Begin(id, nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                             ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing);
                ImGui::TextUnformatted(t.text.c_str());
                ImGui::End();

                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor();
                y -= 8.0f;
            }
        }

        // ================= NOVO EXPLORADOR DE ARQUIVOS PROFISSIONAL =================
        void DrawWindow(float winW, float winH) {
            if (!visible) return;

            ImGui::SetNextWindowSize(ImVec2(std::min(1240.0f, winW - 44.0f), std::min(740.0f, winH - 76.0f)), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowPos(ImVec2(winW * 0.5f, winH * 0.5f + 16.0f), ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14, 12));
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.068f, 0.078f, 0.106f, 0.99f));

            if (!ImGui::Begin("Explorador de Arquivos Pro | Local <-> Remoto", &visible)) {
                ImGui::End();
                ImGui::PopStyleColor();
                ImGui::PopStyleVar();
                return;
            }

            // Snapshot do estado remoto + transferencias sob mutex
            std::string rPath;
            std::vector<FileItem> rEntries;
            std::vector<std::string> rDrives;
            std::map<std::string, std::string> rShortcuts;
            std::set<int> rSel;
            bool ulAct = false, dlAct = false, clipRx = false;
            std::string ulName, dlName, clipName;
            uint64_t ulSent = 0, ulTotal = 0, dlGot = 0, dlTotal = 0, clipGot = 0, clipTot = 0;
            size_t ulDoneCnt = 0, ulTotCnt = 0, dlDoneCnt = 0, dlTotCnt = 0;
            double ulSpeedMB = 0.0, dlSpeedMB = 0.0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                rPath = m_remote_path;
                rEntries = m_remote_entries;
                rDrives = m_remote_drives;
                rShortcuts = m_remote_shortcuts;
                rSel = m_remote_sel;
                ulAct = m_ul_active; ulName = m_ul_filename; ulSent = m_ul_sent; ulTotal = m_ul_total;
                ulDoneCnt = m_ul_batch_done; ulTotCnt = m_ul_batch_total; ulSpeedMB = m_ul_speed_mbps;
                dlAct = m_dl_active; dlName = m_dl_filename; dlGot = m_dl_received; dlTotal = m_dl_expected;
                dlDoneCnt = m_dl_batch_done; dlTotCnt = m_dl_batch_total;
                if (dlAct) {
                    double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_dl_file_start).count();
                    if (sec > 0.05) dlSpeedMB = (dlGot / (1024.0 * 1024.0)) / sec;
                }
                clipRx = m_clip_rx_active; clipName = m_rx_clip_cur_name; clipGot = m_rx_clip_got_bytes; clipTot = m_rx_clip_total_bytes;
            }

            // Header compacto de status
            ImGui::TextColored(ImVec4(0.26f, 0.88f, 0.56f, 1.0f), "[SILENCIOSO]");
            ImGui::SameLine();
            ImGui::TextDisabled("Transferencias e avisos aparecem apenas aqui. Suporta pastas inteiras, selecao multipla (Ctrl/Shift) e Drag & Drop.");
            ImGui::SameLine(ImGui::GetWindowWidth() - 210.0f);
            ImGui::Checkbox("Clipboard Auto (Ctrl+C/V)", &clip_sync_enabled);
            ImGui::Separator();
            ImGui::Spacing();

            bool anyTx = ulAct || dlAct || clipRx;
            float footerH = anyTx ? 66.0f : 32.0f;
            float availH = std::max(200.0f, ImGui::GetContentRegionAvail().y - footerH);
            float centerBarW = 108.0f;
            float colW = (ImGui::GetContentRegionAvail().x - centerBarW - 18.0f) * 0.5f;

            // =================== COLUNA ESQUERDA: SEU PC (LOCAL) ===================
            DrawPane(true, colW, availH, m_local_path, m_local_entries, m_local_drives, m_local_shortcuts,
                     m_local_sel, m_local_anchor, m_local_filter, sizeof(m_local_filter),
                     m_local_edit_path, m_local_path_buf, sizeof(m_local_path_buf),
                     m_local_sort_col, m_local_sort_asc, rPath);

            // =================== COLUNA CENTRAL: ACOES RAPIDAS ===================
            ImGui::SameLine(0, 8.0f);
            ImGui::BeginChild("##CenterTransferBar", ImVec2(centerBarW, availH), false);
            float btnTop = std::max(40.0f, availH * 0.5f - 108.0f);
            ImGui::SetCursorPosY(btnTop);

            bool hasLocalSel = !m_local_sel.empty();
            bool hasRemoteSel = !rSel.empty();

            ImGui::BeginDisabled(!hasLocalSel || rPath.empty());
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.48f, 0.94f, 1.0f));
            if (ImGui::Button("Enviar >>", ImVec2(-1, 36))) StartTransferLocalToRemote(false, rPath);
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Copiar selecionados (arquivos/pastas) para o PC remoto");

            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.42f, 0.12f, 1.0f));
            if (ImGui::Button("Mover >>", ImVec2(-1, 34))) StartTransferLocalToRemote(true, rPath);
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Enviar para o PC remoto e remover do seu PC apos confirmar");
            ImGui::EndDisabled();

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::BeginDisabled(!hasRemoteSel);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.13f, 0.58f, 0.36f, 1.0f));
            if (ImGui::Button("<< Baixar", ImVec2(-1, 36))) StartTransferRemoteToLocal(false, rEntries, rSel);
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Baixar selecionados (arquivos/pastas) para o seu PC");

            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.62f, 0.28f, 0.16f, 1.0f));
            if (ImGui::Button("<< Mover", ImVec2(-1, 34))) StartTransferRemoteToLocal(true, rEntries, rSel);
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Baixar para o seu PC e remover do PC remoto apos confirmar");
            ImGui::EndDisabled();

            ImGui::EndChild();

            // =================== COLUNA DIREITA: PC REMOTO ===================
            ImGui::SameLine(0, 8.0f);
            DrawPane(false, colW, availH, rPath, rEntries, rDrives, rShortcuts,
                     rSel, m_remote_anchor, m_remote_filter, sizeof(m_remote_filter),
                     m_remote_edit_path, m_remote_path_buf, sizeof(m_remote_path_buf),
                     m_remote_sort_col, m_remote_sort_asc, rPath);

            // =================== RODAPE DE PROGRESSO & FILA ===================
            ImGui::Spacing();
            if (anyTx) {
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.095f, 0.115f, 0.165f, 1.0f));
                ImGui::BeginChild("##TxFooter", ImVec2(-1, 56.0f), true, ImGuiWindowFlags_NoScrollbar);
                if (ulAct) {
                    float frac = (ulTotal > 0) ? std::clamp(static_cast<float>(ulSent) / static_cast<float>(ulTotal), 0.0f, 1.0f) : 0.0f;
                    char lbl[256];
                    snprintf(lbl, sizeof(lbl), "Enviando [%zu/%zu]: %s (%s / %s | %.1f MB/s)",
                             ulDoneCnt + 1, std::max<size_t>(1, ulTotCnt), ulName.c_str(),
                             FormatBytes(ulSent).c_str(), FormatBytes(ulTotal).c_str(), ulSpeedMB);
                    ImGui::TextColored(ImVec4(0.42f, 0.78f, 1.0f, 1.0f), "%s", lbl);
                    ImGui::SameLine(ImGui::GetWindowWidth() - 96.0f);
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.18f, 0.20f, 1.0f));
                    if (ImGui::SmallButton("Cancelar##ul")) CancelAllTransfers();
                    ImGui::PopStyleColor();
                    ImGui::ProgressBar(frac, ImVec2(-1, 14.0f));
                } else if (dlAct) {
                    float frac = (dlTotal > 0) ? std::clamp(static_cast<float>(dlGot) / static_cast<float>(dlTotal), 0.0f, 1.0f) : 0.0f;
                    char lbl[256];
                    snprintf(lbl, sizeof(lbl), "Baixando [%zu/%zu]: %s (%s / %s | %.1f MB/s)",
                             dlDoneCnt + 1, std::max<size_t>(1, dlTotCnt), dlName.c_str(),
                             FormatBytes(dlGot).c_str(), FormatBytes(dlTotal).c_str(), dlSpeedMB);
                    ImGui::TextColored(ImVec4(0.28f, 0.90f, 0.56f, 1.0f), "%s", lbl);
                    ImGui::SameLine(ImGui::GetWindowWidth() - 96.0f);
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.18f, 0.20f, 1.0f));
                    if (ImGui::SmallButton("Cancelar##dl")) CancelAllTransfers();
                    ImGui::PopStyleColor();
                    ImGui::ProgressBar(frac, ImVec2(-1, 14.0f));
                } else if (clipRx) {
                    float frac = (clipTot > 0) ? std::clamp(static_cast<float>(clipGot) / static_cast<float>(clipTot), 0.0f, 1.0f) : 0.0f;
                    ImGui::TextColored(ImVec4(0.95f, 0.80f, 0.32f, 1.0f), "Recebendo Clipboard remoto: %s (%s / %s)",
                                       clipName.c_str(), FormatBytes(clipGot).c_str(), FormatBytes(clipTot).c_str());
                    ImGui::ProgressBar(frac, ImVec2(-1, 14.0f));
                }
                ImGui::EndChild();
                ImGui::PopStyleColor();
            } else {
                ImGui::TextDisabled("Dica: Duplo clique em pasta abre | Botao direito para Renomear/Excluir/Mover | Arraste arquivos do Windows Explorer para enviar.");
            }

            // =================== MODAIS (NOVA PASTA / RENOMEAR / EXCLUIR) ===================
            DrawModals(rPath);

            ImGui::End();
            ImGui::PopStyleColor();
            ImGui::PopStyleVar();
        }

    private:
        enum class RxMode { None, ExplorerDownload, ClipBatch, ClipImage };
        enum class UploadTaskKind { ExplorerBatch, ClipFiles, ClipImage };

        struct UploadTask {
            UploadTaskKind kind = UploadTaskKind::ExplorerBatch;
            std::vector<std::string> src_root_paths;
            std::string remote_dest_dir;
            bool delete_local_after = false;
            clip_sync::ClipSnapshot clip_snap;
        };

        struct DlQueueItem {
            std::string remote_full_path;
            std::string rel_path;
            std::string local_base_dir;
            uint64_t size = 0;
            bool delete_after = false;
        };

        static void SortEntries(std::vector<FileItem>& list, int col, bool asc) {
            std::sort(list.begin(), list.end(), [&](const FileItem& a, const FileItem& b) {
                if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
                int cmp = 0;
                if (col == 0) cmp = LowerStr(a.name).compare(LowerStr(b.name));
                else if (col == 1) cmp = LowerStr(a.ext).compare(LowerStr(b.ext));
                else if (col == 2) cmp = (a.size < b.size) ? -1 : ((a.size > b.size) ? 1 : 0);
                else if (col == 3) cmp = a.mtime.compare(b.mtime);
                if (cmp == 0) cmp = LowerStr(a.name).compare(LowerStr(b.name));
                return asc ? (cmp < 0) : (cmp > 0);
            });
        }

        void RefreshLocal() {
            m_local_entries.clear();
            m_local_sel.clear();
            m_local_anchor = -1;
            try {
                fs::path dir(Utf8ToWide(m_local_path));
                std::error_code ec;
                for (const auto& it : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
                    std::error_code ec2;
                    FileItem fi;
                    fi.name = WideToUtf8(it.path().filename().wstring());
                    fi.path = WideToUtf8(it.path().wstring());
                    fi.is_dir = it.is_directory(ec2);
                    fi.size = fi.is_dir ? 0 : it.file_size(ec2);
                    if (ec2) fi.size = 0;
                    fi.mtime = FormatLocalFileTime(it.path());
                    fi.ext = fi.is_dir ? "" : LowerStr(WideToUtf8(it.path().extension().wstring()));
                    m_local_entries.push_back(std::move(fi));
                }
            } catch (...) {}
            SortEntries(m_local_entries, m_local_sort_col, m_local_sort_asc);
        }

        void RequestRemoteDir(const std::string& path = "") {
            std::string target = path;
            if (target.empty()) {
                std::lock_guard<std::mutex> lock(m_mutex);
                target = m_remote_path;
            }
            webrtc_pipeline::SendFileText(json({ {"cmd", "list_dir"}, {"path", target} }).dump());
        }

        void DrawBreadcrumb(bool is_local, const std::string& cur_path, bool& editing, char* edit_buf, size_t buf_sz) {
            ImGui::PushID(is_local ? "bc_l" : "bc_r");
            if (editing) {
                ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 62.0f);
                bool enter = ImGui::InputText("##path_in", edit_buf, buf_sz, ImGuiInputTextFlags_EnterReturnsTrue);
                ImGui::SameLine();
                if (ImGui::SmallButton("Ir") || enter) {
                    editing = false;
                    if (is_local) {
                        m_local_path = edit_buf;
                        RefreshLocal();
                    } else {
                        RequestRemoteDir(edit_buf);
                    }
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("X")) editing = false;
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.13f, 0.15f, 0.21f, 1.0f));
                if (ImGui::SmallButton("Editar")) {
                    strncpy_s(edit_buf, buf_sz, cur_path.c_str(), buf_sz - 1);
                    editing = true;
                }
                ImGui::PopStyleColor();

                // Quebra o caminho em segmentos clicaveis (ex: C:\ > Users > Desktop)
                std::vector<std::pair<std::string, std::string>> segs;
                std::string accum;
                size_t i = 0;
                while (i < cur_path.size()) {
                    size_t sep = cur_path.find_first_of("\\/", i);
                    std::string part = (sep == std::string::npos) ? cur_path.substr(i) : cur_path.substr(i, sep - i);
                    if (!part.empty()) {
                        if (accum.empty()) accum = part + "\\";
                        else accum += (accum.back() == '\\' ? "" : "\\") + part;
                        segs.push_back({ part, accum });
                    }
                    if (sep == std::string::npos) break;
                    i = sep + 1;
                }

                // Mostra os ultimos 4 segmentos para nunca estourar a linha
                size_t startIdx = (segs.size() > 4) ? (segs.size() - 4) : 0;
                if (startIdx > 0) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("...");
                }
                for (size_t k = startIdx; k < segs.size(); ++k) {
                    ImGui::SameLine(0, 4.0f);
                    if (k > startIdx) {
                        ImGui::TextDisabled(">");
                        ImGui::SameLine(0, 4.0f);
                    }
                    ImGui::PushStyleColor(ImGuiCol_Button, (k + 1 == segs.size())
                        ? ImVec4(0.16f, 0.34f, 0.62f, 0.65f) : ImVec4(0.12f, 0.14f, 0.19f, 0.85f));
                    std::string btnId = segs[k].first + "##sg" + std::to_string(k);
                    if (ImGui::SmallButton(btnId.c_str())) {
                        if (is_local) { m_local_path = segs[k].second; RefreshLocal(); }
                        else RequestRemoteDir(segs[k].second);
                    }
                    ImGui::PopStyleColor();
                }
            }
            ImGui::PopID();
        }

        void DrawPane(bool is_local, float w, float h,
                      const std::string& cur_path,
                      const std::vector<FileItem>& entries,
                      const std::vector<std::string>& drives,
                      const std::map<std::string, std::string>& shortcuts,
                      std::set<int>& sel_set, int& anchor_idx,
                      char* filter_buf, size_t filter_sz,
                      bool& edit_mode, char* path_buf, size_t path_buf_sz,
                      int& sort_col, bool& sort_asc,
                      const std::string& remote_path_for_actions) {
            ImGui::PushID(is_local ? "PaneLocal" : "PaneRemote");
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.088f, 0.098f, 0.134f, 1.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10, 10));
            ImGui::BeginChild(is_local ? "##LocalPane" : "##RemotePane", ImVec2(w, h), true);

            // Barra de cabecalho da coluna
            ImVec4 hdrCol = is_local ? ImVec4(0.40f, 0.78f, 1.0f, 1.0f) : ImVec4(0.32f, 0.92f, 0.60f, 1.0f);
            ImGui::TextColored(hdrCol, is_local ? "SEU PC (LOCAL)" : "PC REMOTO");

            // Dropdown de drives + atalhos rapidos
            if (!drives.empty()) {
                ImGui::SameLine();
                ImGui::SetNextItemWidth(68.0f);
                std::string curDrv = (cur_path.size() >= 3) ? cur_path.substr(0, 3) : drives[0];
                if (ImGui::BeginCombo("##drv", curDrv.c_str())) {
                    for (const auto& d : drives) {
                        if (ImGui::Selectable(d.c_str(), d == curDrv)) {
                            if (is_local) { m_local_path = d; RefreshLocal(); }
                            else RequestRemoteDir(d);
                        }
                    }
                    ImGui::EndCombo();
                }
            }
            for (const auto& kv : shortcuts) {
                if (kv.first == "Usuario") continue;
                ImGui::SameLine(0, 4.0f);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.16f, 0.22f, 1.0f));
                if (ImGui::SmallButton(kv.first.c_str())) {
                    if (is_local) { m_local_path = kv.second; RefreshLocal(); }
                    else RequestRemoteDir(kv.second);
                }
                ImGui::PopStyleColor();
            }

            // Linha de acoes + Breadcrumb
            if (ImGui::SmallButton("Subir")) {
                fs::path p(Utf8ToWide(cur_path));
                if (p.has_parent_path() && p.parent_path() != p) {
                    std::string up = WideToUtf8(p.parent_path().wstring());
                    if (is_local) { m_local_path = up; RefreshLocal(); }
                    else RequestRemoteDir(up);
                }
            }
            ImGui::SameLine(0, 4.0f);
            if (ImGui::SmallButton("Atualizar")) {
                if (is_local) RefreshLocal();
                else RequestRemoteDir();
            }
            ImGui::SameLine(0, 4.0f);
            if (ImGui::SmallButton("+ Pasta")) {
                m_modal_is_local = is_local;
                m_modal_base_path = cur_path;
                m_modal_input[0] = '\0';
                m_open_mkdir_modal = true;
            }
            ImGui::SameLine(0, 8.0f);
            DrawBreadcrumb(is_local, cur_path, edit_mode, path_buf, path_buf_sz);

            // Busca/filtro + estatistica
            ImGui::SetNextItemWidth(std::min(220.0f, w * 0.45f));
            ImGui::InputTextWithHint("##flt", "Filtrar arquivos...", filter_buf, filter_sz);
            if (filter_buf[0] != '\0') {
                ImGui::SameLine(0, 4.0f);
                if (ImGui::SmallButton("X##clr")) filter_buf[0] = '\0';
            }
            std::string fltLow = LowerStr(filter_buf);

            uint64_t selBytes = 0;
            for (int idx : sel_set) {
                if (idx >= 0 && idx < static_cast<int>(entries.size())) selBytes += entries[idx].size;
            }
            ImGui::SameLine();
            if (!sel_set.empty()) {
                ImGui::TextColored(hdrCol, "%zu selecionado(s) (%s)", sel_set.size(), FormatBytes(selBytes).c_str());
            } else {
                ImGui::TextDisabled("%zu itens", entries.size());
            }

            ImGui::Separator();

            // Tabela profissional ordenavel
            ImGuiTableFlags tblFlags = ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg |
                                       ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_Resizable |
                                       ImGuiTableFlags_Sortable;
            if (ImGui::BeginTable("##FilesTbl", 4, tblFlags)) {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("Nome", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_DefaultSort, 0.0f, 0);
                ImGui::TableSetupColumn("Tipo", ImGuiTableColumnFlags_WidthFixed, 86.0f, 1);
                ImGui::TableSetupColumn("Tamanho", ImGuiTableColumnFlags_WidthFixed, 82.0f, 2);
                ImGui::TableSetupColumn("Modificado", ImGuiTableColumnFlags_WidthFixed, 118.0f, 3);
                ImGui::TableHeadersRow();

                if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs()) {
                    if (specs->SpecsDirty && specs->SpecsCount > 0) {
                        sort_col = static_cast<int>(specs->Specs[0].ColumnUserID);
                        sort_asc = (specs->Specs[0].SortDirection == ImGuiSortDirection_Ascending);
                        specs->SpecsDirty = false;
                        if (is_local) SortEntries(m_local_entries, sort_col, sort_asc);
                        else {
                            std::lock_guard<std::mutex> lock(m_mutex);
                            SortEntries(m_remote_entries, sort_col, sort_asc);
                        }
                    }
                }

                // Constroi lista filtrada de indices
                std::vector<int> visible_indices;
                visible_indices.reserve(entries.size());
                for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
                    if (!fltLow.empty() && LowerStr(entries[i].name).find(fltLow) == std::string::npos) continue;
                    visible_indices.push_back(i);
                }

                bool trigger_nav = false;
                std::string nav_target;
                bool trigger_ctx_transfer = false;
                bool trigger_ctx_move = false;

                for (size_t row = 0; row < visible_indices.size(); ++row) {
                    int i = visible_indices[row];
                    const auto& it = entries[i];
                    bool is_sel = (sel_set.count(i) > 0);

                    ImGui::TableNextRow(ImGuiTableRowFlags_None, 24.0f);
                    ImGui::TableSetColumnIndex(0);

                    ImVec2 iconPos = ImGui::GetCursorScreenPos();
                    DrawFileIcon(ImGui::GetWindowDrawList(), ImVec2(iconPos.x + 2.0f, iconPos.y + 3.0f), it.is_dir, it.ext);
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 22.0f);

                    std::string rowId = it.name + "##r" + std::to_string(i);
                    if (ImGui::Selectable(rowId.c_str(), is_sel, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick)) {
                        ImGuiIO& io = ImGui::GetIO();
                        if (io.KeyCtrl) {
                            if (is_sel) sel_set.erase(i);
                            else sel_set.insert(i);
                            anchor_idx = i;
                        } else if (io.KeyShift && anchor_idx >= 0) {
                            sel_set.clear();
                            int a = std::min(anchor_idx, i);
                            int b = std::max(anchor_idx, i);
                            for (int idx : visible_indices) {
                                if (idx >= a && idx <= b) sel_set.insert(idx);
                            }
                        } else {
                            sel_set.clear();
                            sel_set.insert(i);
                            anchor_idx = i;
                        }

                        if (!is_local) {
                            std::lock_guard<std::mutex> lock(m_mutex);
                            m_remote_sel = sel_set;
                        }

                        if (ImGui::IsMouseDoubleClicked(0)) {
                            if (it.is_dir) {
                                trigger_nav = true;
                                nav_target = it.path;
                            } else {
                                trigger_ctx_transfer = true;
                            }
                        }
                    }

                    // Menu de contexto (Botao direito)
                    if (ImGui::BeginPopupContextItem(("ctx_" + std::to_string(i)).c_str())) {
                        if (sel_set.count(i) == 0) {
                            sel_set.clear();
                            sel_set.insert(i);
                            if (!is_local) {
                                std::lock_guard<std::mutex> lock(m_mutex);
                                m_remote_sel = sel_set;
                            }
                        }
                        if (ImGui::MenuItem(is_local ? "Enviar para PC Remoto (Copiar)" : "Baixar para Seu PC (Copiar)")) {
                            trigger_ctx_transfer = true;
                        }
                        if (ImGui::MenuItem(is_local ? "Mover para PC Remoto" : "Mover para Seu PC")) {
                            trigger_ctx_move = true;
                        }
                        ImGui::Separator();
                        if (sel_set.size() == 1 && ImGui::MenuItem("Renomear...")) {
                            m_modal_is_local = is_local;
                            m_modal_old_path = it.path;
                            m_modal_base_path = cur_path;
                            strncpy_s(m_modal_input, sizeof(m_modal_input), it.name.c_str(), sizeof(m_modal_input) - 1);
                            m_open_rename_modal = true;
                        }
                        if (ImGui::MenuItem("Copiar Caminho")) {
                            clip_sync::WriteTextToClipboard(it.path);
                            AddToast("Caminho copiado: " + it.path, false, true);
                        }
                        ImGui::Separator();
                        if (ImGui::MenuItem("Excluir Selecionado(s)...")) {
                            m_modal_is_local = is_local;
                            m_modal_del_paths.clear();
                            for (int sidx : sel_set) {
                                if (sidx >= 0 && sidx < static_cast<int>(entries.size()))
                                    m_modal_del_paths.push_back(entries[sidx].path);
                            }
                            m_open_delete_modal = true;
                        }
                        ImGui::EndPopup();
                    }

                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextDisabled("%s", DescribeType(it.is_dir, it.ext).c_str());

                    ImGui::TableSetColumnIndex(2);
                    if (it.is_dir) ImGui::TextDisabled("--");
                    else ImGui::Text("%s", FormatBytes(it.size).c_str());

                    ImGui::TableSetColumnIndex(3);
                    ImGui::TextDisabled("%s", it.mtime.c_str());
                }

                ImGui::EndTable();

                if (trigger_nav) {
                    if (is_local) { m_local_path = nav_target; RefreshLocal(); }
                    else RequestRemoteDir(nav_target);
                } else if (trigger_ctx_transfer || trigger_ctx_move) {
                    if (is_local) StartTransferLocalToRemote(trigger_ctx_move, remote_path_for_actions);
                    else StartTransferRemoteToLocal(trigger_ctx_move, entries, sel_set);
                }
            }

            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
            ImGui::PopID();
        }

        void DrawModals(const std::string& rPath) {
            if (m_open_mkdir_modal) { ImGui::OpenPopup("Nova Pasta"); m_open_mkdir_modal = false; }
            if (ImGui::BeginPopupModal("Nova Pasta", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::Text("Criar pasta em (%s):", m_modal_is_local ? "Seu PC" : "PC Remoto");
                ImGui::TextDisabled("%s", m_modal_base_path.c_str());
                ImGui::SetNextItemWidth(340.0f);
                bool enter = ImGui::InputText("##mk_in", m_modal_input, sizeof(m_modal_input), ImGuiInputTextFlags_EnterReturnsTrue);
                ImGui::Spacing();
                if ((ImGui::Button("Criar", ImVec2(110, 32)) || enter) && strlen(m_modal_input) > 0) {
                    fs::path full = fs::path(Utf8ToWide(m_modal_base_path)) / fs::path(Utf8ToWide(m_modal_input));
                    if (m_modal_is_local) {
                        std::error_code ec;
                        fs::create_directories(full, ec);
                        RefreshLocal();
                        AddToast(ec ? ("Erro ao criar pasta: " + ec.message()) : "Pasta local criada.", static_cast<bool>(ec));
                    } else {
                        webrtc_pipeline::SendFileText(json({ {"cmd", "mkdir"}, {"path", WideToUtf8(full.wstring())} }).dump());
                    }
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancelar", ImVec2(110, 32))) ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }

            if (m_open_rename_modal) { ImGui::OpenPopup("Renomear Item"); m_open_rename_modal = false; }
            if (ImGui::BeginPopupModal("Renomear Item", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::Text("Novo nome (%s):", m_modal_is_local ? "Seu PC" : "PC Remoto");
                ImGui::SetNextItemWidth(340.0f);
                bool enter = ImGui::InputText("##rn_in", m_modal_input, sizeof(m_modal_input), ImGuiInputTextFlags_EnterReturnsTrue);
                ImGui::Spacing();
                if ((ImGui::Button("Salvar", ImVec2(110, 32)) || enter) && strlen(m_modal_input) > 0) {
                    fs::path newp = fs::path(Utf8ToWide(m_modal_base_path)) / fs::path(Utf8ToWide(m_modal_input));
                    if (m_modal_is_local) {
                        std::error_code ec;
                        fs::rename(fs::path(Utf8ToWide(m_modal_old_path)), newp, ec);
                        RefreshLocal();
                        AddToast(ec ? ("Erro ao renomear: " + ec.message()) : "Renomeado com sucesso.", static_cast<bool>(ec));
                    } else {
                        webrtc_pipeline::SendFileText(json({
                            {"cmd", "rename"}, {"old_path", m_modal_old_path}, {"new_path", WideToUtf8(newp.wstring())}
                        }).dump());
                    }
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancelar", ImVec2(110, 32))) ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }

            if (m_open_delete_modal) { ImGui::OpenPopup("Confirmar Exclusao"); m_open_delete_modal = false; }
            if (ImGui::BeginPopupModal("Confirmar Exclusao", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.45f, 1.0f),
                                   "Excluir permanentemente %zu item(ns) em %s?",
                                   m_modal_del_paths.size(), m_modal_is_local ? "SEU PC" : "PC REMOTO");
                for (size_t k = 0; k < std::min<size_t>(5, m_modal_del_paths.size()); ++k) {
                    ImGui::TextDisabled(" - %s", m_modal_del_paths[k].c_str());
                }
                if (m_modal_del_paths.size() > 5) ImGui::TextDisabled(" ... e mais %zu", m_modal_del_paths.size() - 5);
                ImGui::Spacing();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.18f, 0.20f, 1.0f));
                if (ImGui::Button("Excluir", ImVec2(115, 32))) {
                    if (m_modal_is_local) {
                        for (const auto& p : m_modal_del_paths) {
                            std::error_code ec;
                            fs::remove_all(fs::path(Utf8ToWide(p)), ec);
                        }
                        RefreshLocal();
                        AddToast("Item(ns) excluido(s) localmente.");
                    } else {
                        webrtc_pipeline::SendFileText(json({ {"cmd", "delete"}, {"paths", m_modal_del_paths} }).dump());
                    }
                    ImGui::CloseCurrentPopup();
                }
                ImGui::PopStyleColor();
                ImGui::SameLine();
                if (ImGui::Button("Cancelar", ImVec2(115, 32))) ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
            (void)rPath;
        }

        void StartTransferLocalToRemote(bool move_mode, const std::string& remote_dir) {
            if (remote_dir.empty()) return;
            std::vector<std::string> paths;
            for (int idx : m_local_sel) {
                if (idx >= 0 && idx < static_cast<int>(m_local_entries.size())) {
                    paths.push_back(m_local_entries[idx].path);
                }
            }
            if (!paths.empty()) EnqueueExplorerUpload(paths, remote_dir, move_mode);
        }

        void EnqueueExplorerUpload(const std::vector<std::string>& paths, const std::string& remote_dir, bool move_mode) {
            UploadTask t;
            t.kind = UploadTaskKind::ExplorerBatch;
            t.src_root_paths = paths;
            t.remote_dest_dir = remote_dir;
            t.delete_local_after = move_mode;
            EnqueueUploadTask(std::move(t));
        }

        void EnqueueUploadTask(UploadTask t) {
            {
                std::lock_guard<std::mutex> lock(m_ul_q_mutex);
                m_ul_queue.push(std::move(t));
            }
            m_ul_cv.notify_one();
        }

        void StartTransferRemoteToLocal(bool move_mode, const std::vector<FileItem>& rEntries, const std::set<int>& rSel) {
            std::vector<std::string> paths;
            for (int idx : rSel) {
                if (idx >= 0 && idx < static_cast<int>(rEntries.size())) {
                    paths.push_back(rEntries[idx].path);
                }
            }
            if (paths.empty()) return;
            webrtc_pipeline::SendFileText(json({
                {"cmd", "list_tree"}, {"paths", paths}, {"delete_after", move_mode}
            }).dump());
        }

        void TriggerNextQueuedDownload() {
            DlQueueItem next;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_dl_active || m_dl_queue.empty()) return;
                next = m_dl_queue.front();
                m_dl_queue.pop_front();
                m_dl_cur_local_base = next.local_base_dir;
            }
            webrtc_pipeline::SendFileText(json({
                {"cmd", "download_req"},
                {"path", next.remote_full_path},
                {"rel_path", next.rel_path},
                {"delete_after", next.delete_after}
            }).dump());
        }

        void AdvanceDownloadQueue(bool ok, bool moved = false, const std::string& fname = "", uint64_t got = 0) {
            bool finished_batch = false;
            size_t total_items = 0;
            uint64_t total_bytes = 0;
            std::vector<std::string> roots_to_del;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (ok) m_dl_batch_done++;
                if (m_dl_queue.empty()) {
                    finished_batch = true;
                    total_items = m_dl_batch_done;
                    total_bytes = m_dl_batch_bytes_done;
                    roots_to_del.swap(m_dl_delete_roots_after);
                }
            }

            if (!finished_batch) {
                TriggerNextQueuedDownload();
            } else {
                RefreshLocal();
                if (!roots_to_del.empty()) {
                    webrtc_pipeline::SendFileText(json({ {"cmd", "delete"}, {"paths", roots_to_del}, {"req_id", "silent_mv"} }).dump());
                    RequestRemoteDir();
                } else if (moved) {
                    RequestRemoteDir();
                }
                if (ok) {
                    if (total_items > 1) {
                        AddToast((moved ? "Movidos " : "Baixados ") + std::to_string(total_items) + " arquivos (" + FormatBytes(total_bytes) + ")");
                    } else if (!fname.empty()) {
                        AddToast((moved ? "Movido para o seu PC: " : "Baixado para o seu PC: ") + fname + " (" + FormatBytes(got) + ")");
                    }
                } else {
                    AddToast("Download interrompido.", true);
                }
            }
        }

        void CancelAllTransfers() {
            m_cancel_tx = true;
            m_ready_cv.notify_all();
            {
                std::lock_guard<std::mutex> lock(m_ul_q_mutex);
                while (!m_ul_queue.empty()) m_ul_queue.pop();
            }
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_dl_queue.clear();
                m_dl_delete_roots_after.clear();
            }
            webrtc_pipeline::SendFileText(json({ {"cmd", "cancel_transfer"} }).dump());
            AddToast("Transferencias canceladas.", false, true);
        }

        bool SendBinaryPacedAdmin(const uint8_t* data, size_t len, uint64_t* progress_counter = nullptr,
                                  std::chrono::steady_clock::time_point* speed_start = nullptr) {
            constexpr size_t kChunk = 32768;
            size_t off = 0;
            while (off < len) {
                if (m_cancel_tx || !m_ul_worker_running || !webrtc_pipeline::IsFileChannelOpen()) return false;
                while (!m_cancel_tx && m_ul_worker_running && webrtc_pipeline::IsFileChannelOpen() &&
                       webrtc_pipeline::GetFileBufferedAmount() > 393216) {
                    Sleep(3);
                }
                if (m_cancel_tx || !m_ul_worker_running || !webrtc_pipeline::IsFileChannelOpen()) return false;
                size_t n = std::min(kChunk, len - off);
                if (!webrtc_pipeline::SendFileBinary(data + off, n)) return false;
                off += n;
                if (progress_counter) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    *progress_counter += n;
                    if (speed_start) {
                        double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - *speed_start).count();
                        if (sec > 0.05) m_ul_speed_mbps = (*progress_counter / (1024.0 * 1024.0)) / sec;
                    }
                }
            }
            return true;
        }

        bool StreamLocalFilePaced(const fs::path& src, bool track_ui) {
            std::ifstream f(src, std::ios::binary);
            if (!f.is_open()) return false;
            constexpr size_t kChunk = 32768;
            std::vector<uint8_t> buf(kChunk);
            auto t0 = std::chrono::steady_clock::now();
            uint64_t sent_local = 0;

            while (!m_cancel_tx && m_ul_worker_running && f && webrtc_pipeline::IsFileChannelOpen()) {
                while (!m_cancel_tx && m_ul_worker_running && webrtc_pipeline::IsFileChannelOpen() &&
                       webrtc_pipeline::GetFileBufferedAmount() > 393216) {
                    Sleep(3);
                }
                if (m_cancel_tx || !m_ul_worker_running || !webrtc_pipeline::IsFileChannelOpen()) return false;
                f.read(reinterpret_cast<char*>(buf.data()), kChunk);
                std::streamsize got = f.gcount();
                if (got <= 0) break;
                if (!webrtc_pipeline::SendFileBinary(buf.data(), static_cast<size_t>(got))) return false;
                sent_local += static_cast<uint64_t>(got);
                if (track_ui) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_ul_sent = sent_local;
                    double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                    if (sec > 0.05) m_ul_speed_mbps = (sent_local / (1024.0 * 1024.0)) / sec;
                }
            }
            return !m_cancel_tx && m_ul_worker_running && webrtc_pipeline::IsFileChannelOpen();
        }

        void UploadWorkerLoop() {
            while (m_ul_worker_running) {
                UploadTask task;
                {
                    std::unique_lock<std::mutex> lock(m_ul_q_mutex);
                    m_ul_cv.wait(lock, [this]() { return !m_ul_queue.empty() || !m_ul_worker_running; });
                    if (!m_ul_worker_running) break;
                    task = std::move(m_ul_queue.front());
                    m_ul_queue.pop();
                }

                m_cancel_tx = false;

                if (task.kind == UploadTaskKind::ClipImage) {
                    const auto& img = task.clip_snap.image_dib;
                    webrtc_pipeline::SendFileText(json({
                        {"type", "clip_img_begin"}, {"size", img.size()}, {"hash", task.clip_snap.hash}
                    }).dump());
                    bool ok = SendBinaryPacedAdmin(img.data(), img.size());
                    webrtc_pipeline::SendFileText(json({
                        {"type", "clip_img_end"}, {"ok", ok}, {"hash", task.clip_snap.hash}
                    }).dump());
                } else if (task.kind == UploadTaskKind::ClipFiles) {
                    std::string cid = std::to_string(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                    size_t fcount = 0;
                    for (const auto& e : task.clip_snap.expanded_files) if (!e.is_dir) fcount++;

                    webrtc_pipeline::SendFileText(json({
                        {"type", "clip_batch_begin"},
                        {"clip_id", cid},
                        {"roots", task.clip_snap.root_names},
                        {"file_count", fcount},
                        {"total_bytes", task.clip_snap.total_bytes},
                        {"hash", task.clip_snap.hash}
                    }).dump());

                    bool all_ok = true;
                    size_t done_f = 0;
                    for (const auto& e : task.clip_snap.expanded_files) {
                        if (m_cancel_tx || !m_ul_worker_running || !webrtc_pipeline::IsFileChannelOpen()) {
                            all_ok = false; break;
                        }
                        if (e.is_dir) {
                            webrtc_pipeline::SendFileText(json({
                                {"type", "clip_mkdir"}, {"clip_id", cid}, {"rel_path", e.rel_path}
                            }).dump());
                        } else {
                            {
                                std::lock_guard<std::mutex> lock(m_mutex);
                                m_ul_active = true;
                                m_ul_filename = "[Clip] " + e.rel_path;
                                m_ul_sent = 0;
                                m_ul_total = e.size;
                                m_ul_batch_done = done_f;
                                m_ul_batch_total = fcount;
                                m_ul_speed_mbps = 0.0;
                            }
                            webrtc_pipeline::SendFileText(json({
                                {"type", "clip_file_begin"}, {"clip_id", cid},
                                {"rel_path", e.rel_path}, {"size", e.size}
                            }).dump());
                            bool ok = StreamLocalFilePaced(fs::path(Utf8ToWide(e.full_path)), true);
                            webrtc_pipeline::SendFileText(json({
                                {"type", "clip_file_end"}, {"clip_id", cid}, {"ok", ok}
                            }).dump());
                            if (!ok) { all_ok = false; break; }
                            done_f++;
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_ul_active = false;
                    }
                    webrtc_pipeline::SendFileText(json({
                        {"type", "clip_batch_end"}, {"clip_id", cid},
                        {"ok", all_ok}, {"hash", task.clip_snap.hash}
                    }).dump());
                } else if (task.kind == UploadTaskKind::ExplorerBatch) {
                    std::vector<std::string> roots;
                    std::vector<clip_sync::ClipFileEntry> expanded;
                    uint64_t total_b = 0;
                    if (!clip_sync::ExpandPathsToEntries(task.src_root_paths, roots, expanded, total_b)) continue;

                    size_t file_total = 0;
                    for (const auto& e : expanded) if (!e.is_dir) file_total++;
                    size_t file_done = 0;
                    bool all_ok = true;

                    for (const auto& e : expanded) {
                        if (m_cancel_tx || !m_ul_worker_running || !webrtc_pipeline::IsFileChannelOpen()) {
                            all_ok = false; break;
                        }
                        fs::path remote_target = fs::path(Utf8ToWide(task.remote_dest_dir)) / fs::path(Utf8ToWide(e.rel_path));
                        std::string remote_utf8 = WideToUtf8(remote_target.wstring());

                        if (e.is_dir) {
                            webrtc_pipeline::SendFileText(json({
                                {"cmd", "mkdir"}, {"path", remote_utf8}, {"req_id", "silent_mk"}
                            }).dump());
                            continue;
                        }

                        {
                            std::lock_guard<std::mutex> lock(m_mutex);
                            m_ul_active = true;
                            m_ul_filename = e.rel_path;
                            m_ul_sent = 0;
                            m_ul_total = e.size;
                            m_ul_batch_done = file_done;
                            m_ul_batch_total = file_total;
                            m_ul_speed_mbps = 0.0;
                        }
                        {
                            std::lock_guard<std::mutex> lock(m_ready_mutex);
                            m_upload_ready_state = 0;
                            m_upload_done_state = 0;
                        }

                        webrtc_pipeline::SendFileText(json({
                            {"cmd", "upload_begin"}, {"path", remote_utf8}, {"size", e.size}
                        }).dump());

                        int ready = 0;
                        {
                            std::unique_lock<std::mutex> lock(m_ready_mutex);
                            m_ready_cv.wait_for(lock, std::chrono::seconds(8), [this]() {
                                return m_upload_ready_state != 0 || m_cancel_tx || !m_ul_worker_running;
                            });
                            ready = m_upload_ready_state;
                        }
                        if (ready != 1) {
                            AddToast("Host recusou arquivo: " + e.rel_path, true);
                            all_ok = false;
                            break;
                        }

                        bool stream_ok = StreamLocalFilePaced(fs::path(Utf8ToWide(e.full_path)), true);
                        webrtc_pipeline::SendFileText(json({ {"cmd", "upload_end"} }).dump());
                        if (!stream_ok) { all_ok = false; break; }

                        int done = 0;
                        {
                            std::unique_lock<std::mutex> lock(m_ready_mutex);
                            m_ready_cv.wait_for(lock, std::chrono::seconds(8), [this]() {
                                return m_upload_done_state != 0 || m_cancel_tx || !m_ul_worker_running;
                            });
                            done = m_upload_done_state;
                        }
                        if (done != 1) { all_ok = false; break; }
                        file_done++;
                    }

                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_ul_active = false;
                    }

                    if (all_ok) {
                        if (task.delete_local_after) {
                            for (const auto& rp : task.src_root_paths) {
                                std::error_code ec;
                                fs::remove_all(fs::path(Utf8ToWide(rp)), ec);
                            }
                            RefreshLocal();
                        }
                        RequestRemoteDir();
                        std::string label = (roots.size() == 1) ? roots[0] : (std::to_string(roots.size()) + " itens");
                        AddToast((task.delete_local_after ? "Movido para o PC remoto: " : "Enviado para o PC remoto: ")
                                 + label + " (" + FormatBytes(total_b) + ")");
                    } else if (!m_cancel_tx) {
                        AddToast("Erro durante envio para o PC remoto.", true);
                    }
                }
            }
        }

        // Estado local (thread UI)
        std::string m_local_path;
        std::vector<FileItem> m_local_entries;
        std::vector<std::string> m_local_drives;
        std::map<std::string, std::string> m_local_shortcuts;
        std::set<int> m_local_sel;
        int m_local_anchor = -1;
        char m_local_filter[128] = "";
        bool m_local_edit_path = false;
        char m_local_path_buf[512] = "";
        int m_local_sort_col = 0;
        bool m_local_sort_asc = true;

        // Estado remoto + transferencias (protegido por m_mutex)
        std::mutex m_mutex;
        std::string m_remote_path;
        std::vector<FileItem> m_remote_entries;
        std::vector<std::string> m_remote_drives;
        std::map<std::string, std::string> m_remote_shortcuts;
        std::set<int> m_remote_sel;
        int m_remote_anchor = -1;
        char m_remote_filter[128] = "";
        bool m_remote_edit_path = false;
        char m_remote_path_buf[512] = "";
        int m_remote_sort_col = 0;
        bool m_remote_sort_asc = true;

        // Recepcao (Host -> Admin)
        RxMode m_rx_mode = RxMode::None;
        std::ofstream m_dl_file;
        bool m_dl_active = false;
        std::string m_dl_filename;
        std::string m_dl_cur_local_base;
        uint64_t m_dl_expected = 0;
        uint64_t m_dl_received = 0;
        std::chrono::steady_clock::time_point m_dl_file_start{};
        std::deque<DlQueueItem> m_dl_queue;
        std::vector<std::string> m_dl_delete_roots_after;
        size_t m_dl_batch_total = 0;
        size_t m_dl_batch_done = 0;
        uint64_t m_dl_batch_bytes_done = 0;
        std::chrono::steady_clock::time_point m_dl_batch_start{};

        // Clipboard RX
        std::vector<uint8_t> m_rx_img_buf;
        std::string m_rx_clip_id;
        uint64_t m_rx_clip_hash = 0;
        uint64_t m_rx_clip_total_bytes = 0;
        uint64_t m_rx_clip_got_bytes = 0;
        std::string m_rx_clip_cur_name;
        std::vector<std::string> m_rx_clip_roots;
        fs::path m_rx_clip_dir;
        bool m_clip_rx_active = false;
        std::chrono::steady_clock::time_point m_clip_rx_start{};
        LargeClipOffer m_large_offer;

        // Envio (Admin -> Host)
        bool m_ul_active = false;
        std::string m_ul_filename;
        uint64_t m_ul_sent = 0;
        uint64_t m_ul_total = 0;
        size_t m_ul_batch_done = 0;
        size_t m_ul_batch_total = 0;
        double m_ul_speed_mbps = 0.0;

        std::mutex m_ul_q_mutex;
        std::condition_variable m_ul_cv;
        std::queue<UploadTask> m_ul_queue;
        std::atomic<bool> m_ul_worker_running{ false };
        std::atomic<bool> m_cancel_tx{ false };
        std::thread m_ul_worker;

        std::mutex m_ready_mutex;
        std::condition_variable m_ready_cv;
        int m_upload_ready_state = 0;
        int m_upload_done_state = 0;
        std::string m_upload_ready_err;

        std::atomic<uint64_t> m_last_synced_hash{ 0 };

        // Toasts
        std::mutex m_toast_mutex;
        std::deque<ToastNotice> m_toasts;

        // Modais
        bool m_open_mkdir_modal = false;
        bool m_open_rename_modal = false;
        bool m_open_delete_modal = false;
        bool m_modal_is_local = true;
        std::string m_modal_base_path;
        std::string m_modal_old_path;
        std::vector<std::string> m_modal_del_paths;
        char m_modal_input[260] = "";
    };
}
