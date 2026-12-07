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
#include <mutex>
#include <thread>
#include <atomic>
#include <algorithm>
#include <nlohmann/json.hpp>
#include "../core/network/webrtc_pipeline.hpp"

namespace remote_files {

    namespace fs = std::filesystem;
    using json = nlohmann::json;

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

    class HostFileService {
    public:
        void Reset() {
            m_cancel_download = true;
            if (m_download_thread.joinable()) m_download_thread.join();
            std::lock_guard<std::mutex> lock(m_upload_mutex);
            if (m_upload_file.is_open()) m_upload_file.close();
            m_upload_active = false;
        }

        void OnTextMessage(const std::string& msg_str) {
            try {
                json req = json::parse(msg_str);
                std::string cmd = req.value("cmd", "");

                if (cmd == "list_drives") {
                    HandleListDrives();
                } else if (cmd == "list_dir") {
                    HandleListDir(req.value("path", ""));
                } else if (cmd == "mkdir") {
                    HandleMkdir(req.value("path", ""), req.value("req_id", ""));
                } else if (cmd == "delete") {
                    HandleDelete(req.value("path", ""), req.value("req_id", ""));
                } else if (cmd == "rename") {
                    HandleRename(req.value("old_path", ""), req.value("new_path", ""), req.value("req_id", ""));
                } else if (cmd == "upload_begin") {
                    HandleUploadBegin(req.value("path", ""), req.value("size", uint64_t(0)), req.value("req_id", ""));
                } else if (cmd == "upload_end") {
                    HandleUploadEnd(req.value("req_id", ""));
                } else if (cmd == "download_req") {
                    HandleDownloadReq(req.value("path", ""), req.value("req_id", ""), req.value("delete_after", false));
                }
            } catch (...) {}
        }

        void OnBinaryChunk(const uint8_t* data, size_t size) {
            std::lock_guard<std::mutex> lock(m_upload_mutex);
            if (m_upload_active && m_upload_file.is_open() && data && size > 0) {
                m_upload_file.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
                m_upload_received += size;
            }
        }

    private:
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
                        {"size", sz}
                    });
                }
                if (ec) err = ec.message();
            } catch (const std::exception& e) {
                err = e.what();
            }

            // Ordena: pastas primeiro, depois arquivos em ordem alfabetica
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

        void HandleMkdir(const std::string& path_utf8, const std::string& req_id) {
            std::error_code ec;
            bool ok = fs::create_directories(fs::path(Utf8ToWide(path_utf8)), ec);
            webrtc_pipeline::SendFileText(json({
                {"type", "op_result"}, {"op", "mkdir"}, {"req_id", req_id},
                {"ok", ok || !ec}, {"path", path_utf8}, {"error", ec ? ec.message() : ""}
            }).dump());
        }

        void HandleDelete(const std::string& path_utf8, const std::string& req_id) {
            std::error_code ec;
            fs::remove_all(fs::path(Utf8ToWide(path_utf8)), ec);
            webrtc_pipeline::SendFileText(json({
                {"type", "op_result"}, {"op", "delete"}, {"req_id", req_id},
                {"ok", !ec}, {"path", path_utf8}, {"error", ec ? ec.message() : ""}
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
            std::lock_guard<std::mutex> lock(m_upload_mutex);
            if (m_upload_file.is_open()) m_upload_file.close();
            m_upload_path = path_utf8;
            m_upload_expected = expected_size;
            m_upload_received = 0;

            fs::path target(Utf8ToWide(path_utf8));
            std::error_code ec;
            if (target.has_parent_path()) fs::create_directories(target.parent_path(), ec);

            m_upload_file.open(target, std::ios::binary | std::ios::trunc);
            m_upload_active = m_upload_file.is_open();

            webrtc_pipeline::SendFileText(json({
                {"type", "upload_ready"}, {"req_id", req_id},
                {"ok", m_upload_active}, {"path", path_utf8},
                {"error", m_upload_active ? "" : "Falha ao criar arquivo no Host"}
            }).dump());
        }

        void HandleUploadEnd(const std::string& req_id) {
            bool ok = false;
            std::string path_copy;
            uint64_t recv_copy = 0;
            {
                std::lock_guard<std::mutex> lock(m_upload_mutex);
                if (m_upload_file.is_open()) {
                    m_upload_file.flush();
                    ok = m_upload_file.good();
                    m_upload_file.close();
                }
                path_copy = m_upload_path;
                recv_copy = m_upload_received;
                m_upload_active = false;
            }
            webrtc_pipeline::SendFileText(json({
                {"type", "upload_done"}, {"req_id", req_id},
                {"ok", ok}, {"path", path_copy}, {"bytes", recv_copy}
            }).dump());
        }

        void HandleDownloadReq(const std::string& path_utf8, const std::string& req_id, bool delete_after) {
            m_cancel_download = true;
            if (m_download_thread.joinable()) m_download_thread.join();
            m_cancel_download = false;

            m_download_thread = std::thread([this, path_utf8, req_id, delete_after]() {
                fs::path src(Utf8ToWide(path_utf8));
                std::error_code ec;
                if (!fs::exists(src, ec) || fs::is_directory(src, ec)) {
                    webrtc_pipeline::SendFileText(json({
                        {"type", "download_begin"}, {"req_id", req_id}, {"ok", false},
                        {"error", "Arquivo nao encontrado ou e uma pasta."}
                    }).dump());
                    return;
                }

                uint64_t total_size = fs::file_size(src, ec);
                std::ifstream f(src, std::ios::binary);
                if (!f.is_open()) {
                    webrtc_pipeline::SendFileText(json({
                        {"type", "download_begin"}, {"req_id", req_id}, {"ok", false},
                        {"error", "Sem permissao para ler arquivo."}
                    }).dump());
                    return;
                }

                webrtc_pipeline::SendFileText(json({
                    {"type", "download_begin"}, {"req_id", req_id}, {"ok", true},
                    {"name", WideToUtf8(src.filename().wstring())},
                    {"path", path_utf8}, {"size", total_size}, {"delete_after", delete_after}
                }).dump());

                constexpr size_t kChunk = 32768; // 32 KB
                std::vector<uint8_t> buf(kChunk);
                bool completed = true;

                while (!m_cancel_download && f && webrtc_pipeline::IsFileChannelOpen()) {
                    // QoS: pausa envio se fila passar de 512 KB para NUNCA travar o video 60 FPS!
                    while (!m_cancel_download && webrtc_pipeline::IsFileChannelOpen() &&
                           webrtc_pipeline::GetFileBufferedAmount() > 524288) {
                        Sleep(4);
                    }
                    if (m_cancel_download || !webrtc_pipeline::IsFileChannelOpen()) {
                        completed = false;
                        break;
                    }

                    f.read(reinterpret_cast<char*>(buf.data()), kChunk);
                    std::streamsize got = f.gcount();
                    if (got <= 0) break;

                    if (!webrtc_pipeline::SendFileBinary(buf.data(), static_cast<size_t>(got))) {
                        completed = false;
                        break;
                    }
                }
                f.close();

                if (completed && delete_after) {
                    std::error_code del_ec;
                    fs::remove(src, del_ec);
                }

                webrtc_pipeline::SendFileText(json({
                    {"type", "download_end"}, {"req_id", req_id},
                    {"ok", completed}, {"path", path_utf8}, {"deleted_source", completed && delete_after}
                }).dump());
            });
        }

        std::mutex m_upload_mutex;
        std::ofstream m_upload_file;
        std::string m_upload_path;
        uint64_t m_upload_expected = 0;
        uint64_t m_upload_received = 0;
        bool m_upload_active = false;

        std::atomic<bool> m_cancel_download{ false };
        std::thread m_download_thread;
    };
}
