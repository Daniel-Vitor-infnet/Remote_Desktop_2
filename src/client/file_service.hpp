#pragma once
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <nlohmann/json.hpp>
#include "../core/network/webrtc_pipeline.hpp"
#include "../core/clipboard_sync.hpp"

namespace remote_files {

    namespace fs = std::filesystem;
    using json = nlohmann::json;

    inline std::wstring Utf8ToWide(const std::string& s) { return clip_sync::Utf8ToWide(s); }
    inline std::string WideToUtf8(const std::wstring& w) { return clip_sync::WideToUtf8(w); }

    inline std::string FormatFileTime(const fs::path& p) {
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

    inline std::string GetLowerExtension(const fs::path& p) {
        std::string ext = WideToUtf8(p.extension().wstring());
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return ext;
    }

    class HostFileService {
    public:
        ~HostFileService() { Reset(); }

        void StartSession() {
            Reset();
            clip_sync::CleanupOldStaging(120);
            m_worker_running = true;
            m_cancel_current = false;
            m_send_worker = std::thread([this]() { SendWorkerLoop(); });

            // Captura hash inicial do clipboard atual para nao disparar transferencia espontanea ao conectar
            auto initSnap = clip_sync::ReadLocalClipboard();
            m_last_synced_hash = initSnap.hash;

            // Monitor silencioso (HWND_MESSAGE invisivel, 0 foco roubado, 0 notificacao no Host)
            m_clip_monitor.Start([this]() { OnLocalClipboardChanged(); });
        }

        void Reset() {
            m_clip_monitor.Stop();
            m_cancel_current = true;
            m_worker_running = false;
            m_send_cv.notify_all();
            if (m_send_worker.joinable()) m_send_worker.join();
            {
                std::lock_guard<std::mutex> lock(m_send_mutex);
                while (!m_send_queue.empty()) m_send_queue.pop();
            }
            {
                std::lock_guard<std::mutex> lock(m_rx_mutex);
                if (m_rx_file.is_open()) m_rx_file.close();
                m_rx_mode = RxMode::None;
                m_rx_img_buf.clear();
                m_rx_clip_roots.clear();
            }
        }

        void OnTextMessage(const std::string& msg_str) {
            try {
                json req = json::parse(msg_str);
                std::string cmd = req.value("cmd", "");
                if (cmd.empty()) cmd = req.value("type", "");

                if (cmd == "list_drives") {
                    HandleListDrives();
                } else if (cmd == "list_dir") {
                    HandleListDir(req.value("path", ""));
                } else if (cmd == "list_tree") {
                    HandleListTree(req);
                } else if (cmd == "mkdir") {
                    HandleMkdir(req.value("path", ""), req.value("req_id", ""));
                } else if (cmd == "delete") {
                    HandleDelete(req);
                } else if (cmd == "rename") {
                    HandleRename(req.value("old_path", ""), req.value("new_path", ""), req.value("req_id", ""));
                } else if (cmd == "upload_begin") {
                    HandleUploadBegin(req.value("path", ""), req.value("size", uint64_t(0)), req.value("req_id", ""));
                } else if (cmd == "upload_end") {
                    HandleUploadEnd(req.value("req_id", ""));
                } else if (cmd == "download_req") {
                    EnqueueFileDownload(req.value("path", ""), req.value("req_id", ""),
                                        req.value("delete_after", false), req.value("rel_path", ""));
                } else if (cmd == "cancel_transfer") {
                    m_cancel_current = true;
                    std::lock_guard<std::mutex> lock(m_send_mutex);
                    while (!m_send_queue.empty()) m_send_queue.pop();
                }
                // ====== CLIPBOARD UNIVERSAL SILENCIOSO (Admin -> Host) ======
                else if (cmd == "clip_text") {
                    std::string txt = req.value("text", "");
                    uint64_t h = req.value("hash", uint64_t(0));
                    if (!txt.empty()) {
                        m_last_synced_hash = h ? h : clip_sync::HashString(txt);
                        if (clip_sync::WriteTextToClipboard(txt)) {
                            webrtc_pipeline::SendFileText(json({
                                {"type", "clip_applied_ack"}, {"kind", "text"},
                                {"bytes", txt.size()}
                            }).dump());
                        }
                    }
                } else if (cmd == "clip_img_begin") {
                    std::lock_guard<std::mutex> lock(m_rx_mutex);
                    if (m_rx_file.is_open()) m_rx_file.close();
                    m_rx_mode = RxMode::ClipImage;
                    m_rx_img_buf.clear();
                    m_rx_img_buf.reserve(std::min<size_t>(req.value("size", size_t(0)), clip_sync::kMaxClipImgBytes));
                    m_rx_clip_hash = req.value("hash", uint64_t(0));
                } else if (cmd == "clip_img_end") {
                    std::vector<uint8_t> img;
                    uint64_t h = 0;
                    {
                        std::lock_guard<std::mutex> lock(m_rx_mutex);
                        if (m_rx_mode == RxMode::ClipImage) img.swap(m_rx_img_buf);
                        h = m_rx_clip_hash;
                        m_rx_mode = RxMode::None;
                    }
                    if (req.value("ok", false) && !img.empty()) {
                        m_last_synced_hash = h ? h : clip_sync::HashBytes(img.data(), img.size());
                        if (clip_sync::WriteDibImageToClipboard(img)) {
                            webrtc_pipeline::SendFileText(json({
                                {"type", "clip_applied_ack"}, {"kind", "image"}, {"bytes", img.size()}
                            }).dump());
                        }
                    }
                } else if (cmd == "clip_batch_begin") {
                    std::lock_guard<std::mutex> lock(m_rx_mutex);
                    if (m_rx_file.is_open()) m_rx_file.close();
                    m_rx_mode = RxMode::ClipBatch;
                    m_rx_clip_id = req.value("clip_id", "");
                    m_rx_clip_hash = req.value("hash", uint64_t(0));
                    m_rx_clip_total_bytes = req.value("total_bytes", uint64_t(0));
                    m_rx_clip_roots.clear();
                    if (req.contains("roots") && req["roots"].is_array()) {
                        for (const auto& r : req["roots"]) m_rx_clip_roots.push_back(r.get<std::string>());
                    }
                    m_rx_clip_dir = clip_sync::GetStagingRoot() / Utf8ToWide("in_" + m_rx_clip_id);
                    std::error_code ec;
                    fs::create_directories(m_rx_clip_dir, ec);
                } else if (cmd == "clip_mkdir") {
                    std::lock_guard<std::mutex> lock(m_rx_mutex);
                    if (m_rx_mode == RxMode::ClipBatch) {
                        std::string rel = req.value("rel_path", "");
                        if (!rel.empty()) {
                            std::error_code ec;
                            fs::create_directories(m_rx_clip_dir / fs::path(Utf8ToWide(rel)), ec);
                        }
                    }
                } else if (cmd == "clip_file_begin") {
                    std::lock_guard<std::mutex> lock(m_rx_mutex);
                    if (m_rx_mode == RxMode::ClipBatch) {
                        if (m_rx_file.is_open()) m_rx_file.close();
                        std::string rel = req.value("rel_path", "");
                        fs::path dst = m_rx_clip_dir / fs::path(Utf8ToWide(rel));
                        std::error_code ec;
                        if (dst.has_parent_path()) fs::create_directories(dst.parent_path(), ec);
                        m_rx_file.open(dst, std::ios::binary | std::ios::trunc);
                    }
                } else if (cmd == "clip_file_end") {
                    std::lock_guard<std::mutex> lock(m_rx_mutex);
                    if (m_rx_file.is_open()) { m_rx_file.flush(); m_rx_file.close(); }
                } else if (cmd == "clip_batch_end") {
                    std::vector<std::wstring> root_fulls;
                    std::vector<std::string> roots_copy;
                    uint64_t h = 0, total_b = 0;
                    {
                        std::lock_guard<std::mutex> lock(m_rx_mutex);
                        if (m_rx_file.is_open()) { m_rx_file.flush(); m_rx_file.close(); }
                        if (m_rx_mode == RxMode::ClipBatch) {
                            roots_copy = m_rx_clip_roots;
                            h = m_rx_clip_hash;
                            total_b = m_rx_clip_total_bytes;
                            for (const auto& r : m_rx_clip_roots) {
                                fs::path fp = m_rx_clip_dir / fs::path(Utf8ToWide(r));
                                std::error_code ec;
                                if (fs::exists(fp, ec)) root_fulls.push_back(fp.wstring());
                            }
                        }
                        m_rx_mode = RxMode::None;
                    }
                    if (req.value("ok", false) && !root_fulls.empty()) {
                        m_last_synced_hash = h;
                        if (clip_sync::WriteFilesToClipboard(root_fulls)) {
                            std::string summary = (roots_copy.size() == 1)
                                ? roots_copy[0]
                                : (std::to_string(roots_copy.size()) + " itens");
                            webrtc_pipeline::SendFileText(json({
                                {"type", "clip_applied_ack"}, {"kind", "files"},
                                {"summary", summary}, {"bytes", total_b}
                            }).dump());
                        }
                    }
                } else if (cmd == "clip_accept_large") {
                    std::vector<std::string> paths;
                    if (req.contains("paths") && req["paths"].is_array()) {
                        for (const auto& p : req["paths"]) paths.push_back(p.get<std::string>());
                    }
                    if (!paths.empty()) {
                        clip_sync::ClipSnapshot snap;
                        snap.kind = clip_sync::ClipKind::Files;
                        snap.raw_paths = paths;
                        if (clip_sync::ExpandPathsToEntries(snap.raw_paths, snap.root_names, snap.expanded_files, snap.total_bytes)) {
                            snap.hash = req.value("hash", uint64_t(0));
                            EnqueueClipFiles(std::move(snap));
                        }
                    }
                }
            } catch (...) {}
        }

        void OnBinaryChunk(const uint8_t* data, size_t size) {
            if (!data || size == 0) return;
            std::lock_guard<std::mutex> lock(m_rx_mutex);
            if ((m_rx_mode == RxMode::ExplorerUpload || m_rx_mode == RxMode::ClipBatch) && m_rx_file.is_open()) {
                m_rx_file.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
                m_rx_received += size;
            } else if (m_rx_mode == RxMode::ClipImage) {
                if (m_rx_img_buf.size() + size <= clip_sync::kMaxClipImgBytes) {
                    m_rx_img_buf.insert(m_rx_img_buf.end(), data, data + size);
                }
            }
        }

    private:
        enum class RxMode { None, ExplorerUpload, ClipBatch, ClipImage };
        enum class SendKind { ExplorerDownload, ClipFiles, ClipImage };

        struct SendJob {
            SendKind kind = SendKind::ExplorerDownload;
            std::string path;
            std::string rel_path;
            std::string req_id;
            bool delete_after = false;
            clip_sync::ClipSnapshot clip_snap;
        };

        void OnLocalClipboardChanged() {
            if (!webrtc_pipeline::IsFileChannelOpen()) return;
            // Pequeno atraso para apps como Explorer/Chrome finalizarem escrita no Clipboard
            Sleep(35);
            auto snap = clip_sync::ReadLocalClipboard();
            if (snap.kind == clip_sync::ClipKind::None || snap.hash == 0) return;
            if (snap.hash == m_last_synced_hash.load()) return;
            m_last_synced_hash = snap.hash;

            if (snap.kind == clip_sync::ClipKind::Text) {
                webrtc_pipeline::SendFileText(json({
                    {"type", "clip_text"}, {"text", snap.text}, {"hash", snap.hash}
                }).dump());
            } else if (snap.kind == clip_sync::ClipKind::Image) {
                SendJob job;
                job.kind = SendKind::ClipImage;
                job.clip_snap = std::move(snap);
                {
                    std::lock_guard<std::mutex> lock(m_send_mutex);
                    m_send_queue.push(std::move(job));
                }
                m_send_cv.notify_one();
            } else if (snap.kind == clip_sync::ClipKind::Files) {
                if (snap.total_bytes <= clip_sync::kAutoClipMaxBytes) {
                    EnqueueClipFiles(std::move(snap));
                } else {
                    std::string cid = std::to_string(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                    webrtc_pipeline::SendFileText(json({
                        {"type", "clip_large_offer"},
                        {"clip_id", cid},
                        {"roots", snap.root_names},
                        {"paths", snap.raw_paths},
                        {"total_bytes", snap.total_bytes},
                        {"hash", snap.hash}
                    }).dump());
                }
            }
        }

        void EnqueueClipFiles(clip_sync::ClipSnapshot snap) {
            SendJob job;
            job.kind = SendKind::ClipFiles;
            job.clip_snap = std::move(snap);
            {
                std::lock_guard<std::mutex> lock(m_send_mutex);
                m_send_queue.push(std::move(job));
            }
            m_send_cv.notify_one();
        }

        void EnqueueFileDownload(const std::string& path, const std::string& req_id, bool delete_after, const std::string& rel_path) {
            SendJob job;
            job.kind = SendKind::ExplorerDownload;
            job.path = path;
            job.req_id = req_id;
            job.delete_after = delete_after;
            job.rel_path = rel_path;
            {
                std::lock_guard<std::mutex> lock(m_send_mutex);
                m_send_queue.push(std::move(job));
            }
            m_send_cv.notify_one();
        }

        bool SendBinaryPaced(const uint8_t* data, size_t len) {
            constexpr size_t kChunk = 32768;
            size_t off = 0;
            while (off < len) {
                if (m_cancel_current || !m_worker_running || !webrtc_pipeline::IsFileChannelOpen()) return false;
                while (!m_cancel_current && m_worker_running && webrtc_pipeline::IsFileChannelOpen() &&
                       webrtc_pipeline::GetFileBufferedAmount() > 393216) {
                    Sleep(3);
                }
                if (m_cancel_current || !m_worker_running || !webrtc_pipeline::IsFileChannelOpen()) return false;
                size_t n = std::min(kChunk, len - off);
                if (!webrtc_pipeline::SendFileBinary(data + off, n)) return false;
                off += n;
            }
            return true;
        }

        bool StreamFilePaced(const fs::path& src) {
            std::ifstream f(src, std::ios::binary);
            if (!f.is_open()) return false;
            constexpr size_t kChunk = 32768;
            std::vector<uint8_t> buf(kChunk);
            while (!m_cancel_current && m_worker_running && f && webrtc_pipeline::IsFileChannelOpen()) {
                while (!m_cancel_current && m_worker_running && webrtc_pipeline::IsFileChannelOpen() &&
                       webrtc_pipeline::GetFileBufferedAmount() > 393216) {
                    Sleep(3);
                }
                if (m_cancel_current || !m_worker_running || !webrtc_pipeline::IsFileChannelOpen()) return false;
                f.read(reinterpret_cast<char*>(buf.data()), kChunk);
                std::streamsize got = f.gcount();
                if (got <= 0) break;
                if (!webrtc_pipeline::SendFileBinary(buf.data(), static_cast<size_t>(got))) return false;
            }
            return !m_cancel_current && m_worker_running && webrtc_pipeline::IsFileChannelOpen();
        }

        void SendWorkerLoop() {
            while (m_worker_running) {
                SendJob job;
                {
                    std::unique_lock<std::mutex> lock(m_send_mutex);
                    m_send_cv.wait(lock, [this]() { return !m_send_queue.empty() || !m_worker_running; });
                    if (!m_worker_running) break;
                    job = std::move(m_send_queue.front());
                    m_send_queue.pop();
                }

                m_cancel_current = false;

                if (job.kind == SendKind::ExplorerDownload) {
                    fs::path src(Utf8ToWide(job.path));
                    std::error_code ec;
                    if (!fs::exists(src, ec) || fs::is_directory(src, ec)) {
                        webrtc_pipeline::SendFileText(json({
                            {"type", "download_begin"}, {"req_id", job.req_id}, {"ok", false},
                            {"error", "Arquivo nao encontrado ou e uma pasta."}
                        }).dump());
                        continue;
                    }
                    uint64_t total_size = fs::file_size(src, ec);
                    webrtc_pipeline::SendFileText(json({
                        {"type", "download_begin"}, {"req_id", job.req_id}, {"ok", true},
                        {"name", WideToUtf8(src.filename().wstring())},
                        {"rel_path", job.rel_path},
                        {"path", job.path}, {"size", total_size}, {"delete_after", job.delete_after}
                    }).dump());

                    bool ok = StreamFilePaced(src);
                    if (ok && job.delete_after) {
                        std::error_code del_ec;
                        fs::remove(src, del_ec);
                    }
                    webrtc_pipeline::SendFileText(json({
                        {"type", "download_end"}, {"req_id", job.req_id},
                        {"ok", ok}, {"path", job.path}, {"deleted_source", ok && job.delete_after}
                    }).dump());
                } else if (job.kind == SendKind::ClipImage) {
                    const auto& img = job.clip_snap.image_dib;
                    webrtc_pipeline::SendFileText(json({
                        {"type", "clip_img_begin"}, {"size", img.size()}, {"hash", job.clip_snap.hash}
                    }).dump());
                    bool ok = SendBinaryPaced(img.data(), img.size());
                    webrtc_pipeline::SendFileText(json({
                        {"type", "clip_img_end"}, {"ok", ok}, {"hash", job.clip_snap.hash}
                    }).dump());
                } else if (job.kind == SendKind::ClipFiles) {
                    std::string cid = std::to_string(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                    size_t fcount = 0;
                    for (const auto& e : job.clip_snap.expanded_files) if (!e.is_dir) fcount++;

                    webrtc_pipeline::SendFileText(json({
                        {"type", "clip_batch_begin"},
                        {"clip_id", cid},
                        {"roots", job.clip_snap.root_names},
                        {"file_count", fcount},
                        {"total_bytes", job.clip_snap.total_bytes},
                        {"hash", job.clip_snap.hash}
                    }).dump());

                    bool all_ok = true;
                    for (const auto& e : job.clip_snap.expanded_files) {
                        if (m_cancel_current || !m_worker_running || !webrtc_pipeline::IsFileChannelOpen()) {
                            all_ok = false; break;
                        }
                        if (e.is_dir) {
                            webrtc_pipeline::SendFileText(json({
                                {"type", "clip_mkdir"}, {"clip_id", cid}, {"rel_path", e.rel_path}
                            }).dump());
                        } else {
                            webrtc_pipeline::SendFileText(json({
                                {"type", "clip_file_begin"}, {"clip_id", cid},
                                {"rel_path", e.rel_path}, {"size", e.size}
                            }).dump());
                            bool ok = StreamFilePaced(fs::path(Utf8ToWide(e.full_path)));
                            webrtc_pipeline::SendFileText(json({
                                {"type", "clip_file_end"}, {"clip_id", cid}, {"ok", ok}
                            }).dump());
                            if (!ok) { all_ok = false; break; }
                        }
                    }
                    webrtc_pipeline::SendFileText(json({
                        {"type", "clip_batch_end"}, {"clip_id", cid},
                        {"ok", all_ok}, {"hash", job.clip_snap.hash}
                    }).dump());
                }
            }
        }

        void HandleListDrives() {
            json drives = json::array();
            wchar_t buf[512] = {};
            DWORD n = GetLogicalDriveStringsW(511, buf);
            for (const wchar_t* p = buf; p < buf + n && *p; p += wcslen(p) + 1) {
                drives.push_back(WideToUtf8(p));
            }

            json shortcuts = json::object();
            wchar_t profile[MAX_PATH] = {};
            if (GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH) > 0) {
                fs::path base(profile);
                if (fs::exists(base / L"Desktop"))   shortcuts["Desktop"]   = WideToUtf8((base / L"Desktop").wstring());
                if (fs::exists(base / L"Downloads")) shortcuts["Downloads"] = WideToUtf8((base / L"Downloads").wstring());
                if (fs::exists(base / L"Documents")) shortcuts["Documents"] = WideToUtf8((base / L"Documents").wstring());
                shortcuts["Usuario"] = WideToUtf8(base.wstring());
            }

            webrtc_pipeline::SendFileText(json({
                {"type", "drives_list"},
                {"drives", drives},
                {"shortcuts", shortcuts}
            }).dump());
        }

        void HandleListDir(const std::string& path_utf8) {
            std::wstring wpath = Utf8ToWide(path_utf8);
            if (wpath.empty()) {
                wchar_t profile[MAX_PATH] = {};
                if (GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH) > 0) {
                    wpath = (fs::path(profile) / L"Desktop").wstring();
                } else {
                    wpath = L"C:\\";
                }
            }

            json entries = json::array();
            std::string err;
            try {
                fs::path dir(wpath);
                std::error_code ec;
                for (const auto& it : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
                    std::error_code ec2;
                    bool is_dir = it.is_directory(ec2);
                    uint64_t sz = is_dir ? 0 : it.file_size(ec2);
                    if (ec2) sz = 0;
                    entries.push_back({
                        {"name", WideToUtf8(it.path().filename().wstring())},
                        {"path", WideToUtf8(it.path().wstring())},
                        {"is_dir", is_dir},
                        {"size", sz},
                        {"mtime", FormatFileTime(it.path())},
                        {"ext", is_dir ? "" : GetLowerExtension(it.path())}
                    });
                }
                if (ec) err = ec.message();
            } catch (const std::exception& e) {
                err = e.what();
            }

            std::sort(entries.begin(), entries.end(), [](const json& a, const json& b) {
                bool da = a.value("is_dir", false);
                bool db = b.value("is_dir", false);
                if (da != db) return da > db;
                std::string na = a.value("name", "");
                std::string nb = b.value("name", "");
                std::transform(na.begin(), na.end(), na.begin(), ::tolower);
                std::transform(nb.begin(), nb.end(), nb.begin(), ::tolower);
                return na < nb;
            });

            webrtc_pipeline::SendFileText(json({
                {"type", "dir_list"},
                {"path", WideToUtf8(wpath)},
                {"entries", entries},
                {"error", err}
            }).dump());
        }

        void HandleListTree(const json& req) {
            std::vector<std::string> paths;
            if (req.contains("paths") && req["paths"].is_array()) {
                for (const auto& p : req["paths"]) paths.push_back(p.get<std::string>());
            }
            std::vector<std::string> roots;
            std::vector<clip_sync::ClipFileEntry> expanded;
            uint64_t total_bytes = 0;
            clip_sync::ExpandPathsToEntries(paths, roots, expanded, total_bytes);

            json items = json::array();
            for (const auto& e : expanded) {
                items.push_back({
                    {"full_path", e.full_path},
                    {"rel_path", e.rel_path},
                    {"is_dir", e.is_dir},
                    {"size", e.size}
                });
            }
            webrtc_pipeline::SendFileText(json({
                {"type", "tree_list"},
                {"req_id", req.value("req_id", "")},
                {"delete_after", req.value("delete_after", false)},
                {"root_paths", paths},
                {"total_bytes", total_bytes},
                {"items", items}
            }).dump());
        }

        void HandleMkdir(const std::string& path_utf8, const std::string& req_id) {
            std::error_code ec;
            bool ok = fs::create_directories(fs::path(Utf8ToWide(path_utf8)), ec);
            webrtc_pipeline::SendFileText(json({
                {"type", "op_result"}, {"op", "mkdir"}, {"req_id", req_id},
                {"ok", ok || !ec}, {"path", path_utf8}, {"error", ec ? ec.message() : ""}
            }).dump());
        }

        void HandleDelete(const json& req) {
            std::string req_id = req.value("req_id", "");
            std::vector<std::string> targets;
            if (req.contains("paths") && req["paths"].is_array()) {
                for (const auto& p : req["paths"]) targets.push_back(p.get<std::string>());
            } else if (req.contains("path")) {
                targets.push_back(req.value("path", ""));
            }
            bool all_ok = true;
            std::string err;
            for (const auto& t : targets) {
                if (t.empty()) continue;
                std::error_code ec;
                fs::remove_all(fs::path(Utf8ToWide(t)), ec);
                if (ec) { all_ok = false; err = ec.message(); }
            }
            webrtc_pipeline::SendFileText(json({
                {"type", "op_result"}, {"op", "delete"}, {"req_id", req_id},
                {"ok", all_ok}, {"error", err}
            }).dump());
        }

        void HandleRename(const std::string& old_utf8, const std::string& new_utf8, const std::string& req_id) {
            std::error_code ec;
            fs::rename(fs::path(Utf8ToWide(old_utf8)), fs::path(Utf8ToWide(new_utf8)), ec);
            webrtc_pipeline::SendFileText(json({
                {"type", "op_result"}, {"op", "rename"}, {"req_id", req_id},
                {"ok", !ec}, {"path", new_utf8}, {"error", ec ? ec.message() : ""}
            }).dump());
        }

        void HandleUploadBegin(const std::string& path_utf8, uint64_t expected_size, const std::string& req_id) {
            std::lock_guard<std::mutex> lock(m_rx_mutex);
            if (m_rx_file.is_open()) m_rx_file.close();
            m_rx_mode = RxMode::ExplorerUpload;
            m_rx_path = path_utf8;
            m_rx_expected = expected_size;
            m_rx_received = 0;

            fs::path target(Utf8ToWide(path_utf8));
            std::error_code ec;
            if (target.has_parent_path()) fs::create_directories(target.parent_path(), ec);

            m_rx_file.open(target, std::ios::binary | std::ios::trunc);
            bool active = m_rx_file.is_open();
            if (!active) m_rx_mode = RxMode::None;

            webrtc_pipeline::SendFileText(json({
                {"type", "upload_ready"}, {"req_id", req_id},
                {"ok", active}, {"path", path_utf8},
                {"error", active ? "" : "Falha ao criar arquivo no Host"}
            }).dump());
        }

        void HandleUploadEnd(const std::string& req_id) {
            bool ok = false;
            std::string path_copy;
            uint64_t recv_copy = 0;
            {
                std::lock_guard<std::mutex> lock(m_rx_mutex);
                if (m_rx_file.is_open()) {
                    m_rx_file.flush();
                    ok = m_rx_file.good();
                    m_rx_file.close();
                }
                path_copy = m_rx_path;
                recv_copy = m_rx_received;
                m_rx_mode = RxMode::None;
            }
            webrtc_pipeline::SendFileText(json({
                {"type", "upload_done"}, {"req_id", req_id},
                {"ok", ok}, {"path", path_copy}, {"bytes", recv_copy}
            }).dump());
        }

        // Recepcao (Admin -> Host)
        std::mutex m_rx_mutex;
        RxMode m_rx_mode = RxMode::None;
        std::ofstream m_rx_file;
        std::string m_rx_path;
        uint64_t m_rx_expected = 0;
        uint64_t m_rx_received = 0;
        std::vector<uint8_t> m_rx_img_buf;
        std::string m_rx_clip_id;
        uint64_t m_rx_clip_hash = 0;
        uint64_t m_rx_clip_total_bytes = 0;
        std::vector<std::string> m_rx_clip_roots;
        fs::path m_rx_clip_dir;

        // Envio (Host -> Admin) serializado em fila unica
        std::mutex m_send_mutex;
        std::condition_variable m_send_cv;
        std::queue<SendJob> m_send_queue;
        std::atomic<bool> m_worker_running{ false };
        std::atomic<bool> m_cancel_current{ false };
        std::thread m_send_worker;

        // Monitor silencioso de Clipboard do Host
        std::atomic<uint64_t> m_last_synced_hash{ 0 };
        clip_sync::SilentClipboardMonitor m_clip_monitor;
    };
}
