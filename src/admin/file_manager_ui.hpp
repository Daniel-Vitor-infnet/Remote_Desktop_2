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
#include <deque>
#include <mutex>
#include <thread>
#include <atomic>
#include <chrono>
#include <algorithm>
#include <cstdio>
#include <nlohmann/json.hpp>
#include "../core/network/webrtc_pipeline.hpp"

namespace admin_files {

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

    struct FileItem {
        std::string name;
        std::string path;
        bool is_dir = false;
        uint64_t size = 0;
    };

    struct ToastNotice {
        std::string text;
        bool is_error = false;
        std::chrono::steady_clock::time_point created;
    };

    class AdminFileManager {
    public:
        bool visible = false;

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

        void ResetSession() {
            m_cancel_upload = true;
            if (m_upload_thread.joinable()) m_upload_thread.join();
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_dl_file.is_open()) m_dl_file.close();
                m_dl_active = false;
                m_ul_active = false;
                m_remote_entries.clear();
                m_remote_drives.clear();
                m_remote_shortcuts.clear();
                m_remote_path.clear();
                m_remote_sel = -1;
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

        void AddToast(const std::string& msg, bool is_error = false) {
            std::lock_guard<std::mutex> lock(m_toast_mutex);
            m_toasts.push_back({ msg, is_error, std::chrono::steady_clock::now() });
            while (m_toasts.size() > 5) m_toasts.pop_front();
        }

        // Callbacks do file_channel (chamados na thread WebRTC)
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
                            list.push_back(std::move(it));
                        }
                    }
                    std::string err = msg.value("error", "");
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_remote_path = msg.value("path", m_remote_path);
                        m_remote_entries = std::move(list);
                        m_remote_sel = -1;
                    }
                    if (!err.empty()) AddToast("Aviso remoto: " + err, true);
                } else if (tipo == "op_result") {
                    std::string op = msg.value("op", "");
                    bool ok = msg.value("ok", false);
                    std::string err = msg.value("error", "");
                    if (ok) {
                        AddToast("Operacao remota (" + op + ") concluida.");
                        RequestRemoteDir();
                    } else {
                        AddToast("Falha em " + op + ": " + err, true);
                    }
                } else if (tipo == "upload_ready") {
                    bool ok = msg.value("ok", false);
                    if (!ok) {
                        AddToast("Host recusou upload: " + msg.value("error", ""), true);
                        m_upload_ready_state = -1;
                    } else {
                        m_upload_ready_state = 1;
                    }
                } else if (tipo == "upload_done") {
                    bool ok = msg.value("ok", false);
                    uint64_t bytes = msg.value("bytes", uint64_t(0));
                    std::string local_to_delete;
                    std::string fname;
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_ul_active = false;
                        fname = m_ul_filename;
                        if (ok && m_ul_move_delete_local) {
                            local_to_delete = m_ul_local_src;
                        }
                        m_ul_move_delete_local = false;
                    }
                    if (ok) {
                        if (!local_to_delete.empty()) {
                            std::error_code ec;
                            fs::remove(fs::path(Utf8ToWide(local_to_delete)), ec);
                            RefreshLocal();
                            AddToast("Movido para o PC remoto: " + fname + " (" + FormatBytes(bytes) + ")");
                        } else {
                            AddToast("Enviado para o PC remoto: " + fname + " (" + FormatBytes(bytes) + ")");
                        }
                        RequestRemoteDir();
                    } else {
                        AddToast("Erro ao gravar no PC remoto: " + fname, true);
                    }
                } else if (tipo == "download_begin") {
                    bool ok = msg.value("ok", false);
                    if (!ok) {
                        AddToast("Falha ao baixar: " + msg.value("error", ""), true);
                        return;
                    }
                    std::string name = msg.value("name", "arquivo.bin");
                    uint64_t sz = msg.value("size", uint64_t(0));
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_dl_file.is_open()) m_dl_file.close();
                    fs::path dst = fs::path(Utf8ToWide(m_local_path)) / fs::path(Utf8ToWide(name));
                    m_dl_file.open(dst, std::ios::binary | std::ios::trunc);
                    m_dl_active = m_dl_file.is_open();
                    m_dl_filename = name;
                    m_dl_expected = sz;
                    m_dl_received = 0;
                    if (!m_dl_active) AddToast("Nao foi possivel criar arquivo local: " + name, true);
                } else if (tipo == "download_end") {
                    bool ok = msg.value("ok", false);
                    bool moved = msg.value("deleted_source", false);
                    std::string fname;
                    uint64_t got = 0;
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        if (m_dl_file.is_open()) { m_dl_file.flush(); m_dl_file.close(); }
                        m_dl_active = false;
                        fname = m_dl_filename;
                        got = m_dl_received;
                    }
                    if (ok) {
                        RefreshLocal();
                        if (moved) {
                            RequestRemoteDir();
                            AddToast("Movido para o seu PC: " + fname + " (" + FormatBytes(got) + ")");
                        } else {
                            AddToast("Baixado para o seu PC: " + fname + " (" + FormatBytes(got) + ")");
                        }
                    } else {
                        AddToast("Download interrompido: " + fname, true);
                    }
                }
            } catch (...) {}
        }

        void OnRemoteBinary(const uint8_t* data, size_t size) {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_dl_active && m_dl_file.is_open() && data && size > 0) {
                m_dl_file.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
                m_dl_received += size;
            }
        }

        // Renderiza notificacoes Toast APENAS no Painel Admin (mesmo se a janela de Arquivos estiver fechada!)
        void DrawToasts(float winW, float winH) {
            std::vector<ToastNotice> active;
            auto now = std::chrono::steady_clock::now();
            {
                std::lock_guard<std::mutex> lock(m_toast_mutex);
                while (!m_toasts.empty() &&
                       std::chrono::duration_cast<std::chrono::milliseconds>(now - m_toasts.front().created).count() > 4500) {
                    m_toasts.pop_front();
                }
                active.assign(m_toasts.begin(), m_toasts.end());
            }
            if (active.empty()) return;

            float y = winH - 22.0f;
            for (int i = static_cast<int>(active.size()) - 1; i >= 0; --i) {
                const auto& t = active[i];
                ImVec2 txtSz = ImGui::CalcTextSize(t.text.c_str());
                float boxW = std::min(520.0f, txtSz.x + 32.0f);
                float boxH = 38.0f;
                y -= boxH;

                ImGui::SetNextWindowPos(ImVec2(winW - boxW - 18.0f, y));
                ImGui::SetNextWindowSize(ImVec2(boxW, boxH));
                ImGui::PushStyleColor(ImGuiCol_WindowBg, t.is_error
                    ? ImVec4(0.55f, 0.14f, 0.16f, 0.94f)
                    : ImVec4(0.10f, 0.36f, 0.24f, 0.94f));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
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

        // Desenha a janela profissional de Gerenciador de Arquivos Duas Colunas (Local <-> Remoto)
        void DrawWindow(float winW, float winH) {
            if (!visible) return;

            ImGui::SetNextWindowSize(ImVec2(std::min(1120.0f, winW - 60.0f), std::min(680.0f, winH - 90.0f)), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowPos(ImVec2(winW * 0.5f, winH * 0.5f + 16.0f), ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));

            if (!ImGui::Begin("Gerenciador de Arquivos (Local <-> Remoto) | Silencioso no PC Remoto", &visible)) {
                ImGui::End();
                return;
            }

            // Copia estado remoto sob mutex
            std::string rPath;
            std::vector<FileItem> rEntries;
            std::vector<std::string> rDrives;
            std::map<std::string, std::string> rShortcuts;
            bool ulAct = false, dlAct = false;
            std::string ulName, dlName;
            uint64_t ulSent = 0, ulTotal = 0, dlGot = 0, dlTotal = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                rPath = m_remote_path;
                rEntries = m_remote_entries;
                rDrives = m_remote_drives;
                rShortcuts = m_remote_shortcuts;
                ulAct = m_ul_active; ulName = m_ul_filename; ulSent = m_ul_sent; ulTotal = m_ul_total;
                dlAct = m_dl_active; dlName = m_dl_filename; dlGot = m_dl_received; dlTotal = m_dl_expected;
            }

            float panelH = ImGui::GetContentRegionAvail().y - ((ulAct || dlAct) ? 92.0f : 56.0f);
            float colW = (ImGui::GetContentRegionAvail().x - 12.0f) * 0.5f;

            // =================== COLUNA ESQUERDA: LOCAL (SEU PC) ===================
            ImGui::BeginChild("##LocalPane", ImVec2(colW, panelH), true);
            ImGui::TextColored(ImVec4(0.40f, 0.78f, 1.0f, 1.0f), "SEU PC (LOCAL)");
            ImGui::SameLine();
            for (const auto& kv : m_local_shortcuts) {
                ImGui::SameLine();
                if (ImGui::SmallButton((kv.first + "##ls").c_str())) {
                    m_local_path = kv.second;
                    RefreshLocal();
                }
            }
            for (const auto& drv : m_local_drives) {
                ImGui::SameLine();
                if (ImGui::SmallButton((drv + "##ld").c_str())) {
                    m_local_path = drv;
                    RefreshLocal();
                }
            }

            if (ImGui::Button("Subir##l")) {
                fs::path p(Utf8ToWide(m_local_path));
                if (p.has_parent_path() && p.parent_path() != p) {
                    m_local_path = WideToUtf8(p.parent_path().wstring());
                    RefreshLocal();
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Atualizar##l")) RefreshLocal();
            ImGui::SameLine();
            ImGui::TextDisabled("%s", m_local_path.c_str());

            ImGui::Separator();
            if (ImGui::BeginTable("##LocalTbl", 2, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("Nome", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Tamanho", ImGuiTableColumnFlags_WidthFixed, 92.0f);
                ImGui::TableHeadersRow();

                for (int i = 0; i < static_cast<int>(m_local_entries.size()); ++i) {
                    const auto& it = m_local_entries[i];
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    std::string lbl = (it.is_dir ? "[DIR] " : "      ") + it.name + "##lf" + std::to_string(i);
                    bool sel = (m_local_sel == i);
                    if (ImGui::Selectable(lbl.c_str(), sel, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick)) {
                        m_local_sel = i;
                        if (ImGui::IsMouseDoubleClicked(0) && it.is_dir) {
                            m_local_path = it.path;
                            RefreshLocal();
                            break;
                        }
                    }
                    ImGui::TableSetColumnIndex(1);
                    if (it.is_dir) ImGui::TextDisabled("Pasta");
                    else ImGui::TextUnformatted(FormatBytes(it.size).c_str());
                }
                ImGui::EndTable();
            }
            ImGui::EndChild();

            // =================== COLUNA DIREITA: REMOTO (PC CONTROLADO) ===================
            ImGui::SameLine(0, 12.0f);
            ImGui::BeginChild("##RemotePane", ImVec2(colW, panelH), true);
            ImGui::TextColored(ImVec4(0.35f, 0.92f, 0.56f, 1.0f), "PC REMOTO");
            for (const auto& kv : rShortcuts) {
                ImGui::SameLine();
                if (ImGui::SmallButton((kv.first + "##rs").c_str())) {
                    RequestRemoteDir(kv.second);
                }
            }
            for (const auto& drv : rDrives) {
                ImGui::SameLine();
                if (ImGui::SmallButton((drv + "##rd").c_str())) {
                    RequestRemoteDir(drv);
                }
            }

            if (ImGui::Button("Subir##r")) {
                fs::path p(Utf8ToWide(rPath));
                if (p.has_parent_path() && p.parent_path() != p) {
                    RequestRemoteDir(WideToUtf8(p.parent_path().wstring()));
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Atualizar##r")) RequestRemoteDir(rPath);
            ImGui::SameLine();
            if (ImGui::Button("Nova Pasta##r")) {
                m_mkdir_buf[0] = '\0';
                ImGui::OpenPopup("NovaPastaRemota");
            }
            ImGui::SameLine();
            ImGui::TextDisabled("%s", rPath.empty() ? "Carregando..." : rPath.c_str());

            if (ImGui::BeginPopupModal("NovaPastaRemota", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::Text("Criar pasta em: %s", rPath.c_str());
                ImGui::SetNextItemWidth(300);
                bool enterOk = ImGui::InputText("##mkdir_name", m_mkdir_buf, sizeof(m_mkdir_buf), ImGuiInputTextFlags_EnterReturnsTrue);
                if ((ImGui::Button("Criar", ImVec2(100, 32)) || enterOk) && strlen(m_mkdir_buf) > 0) {
                    fs::path np = fs::path(Utf8ToWide(rPath)) / fs::path(Utf8ToWide(m_mkdir_buf));
                    webrtc_pipeline::SendFileText(json({
                        {"cmd", "mkdir"}, {"path", WideToUtf8(np.wstring())}, {"req_id", "mk"}
                    }).dump());
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancelar", ImVec2(100, 32))) ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }

            ImGui::Separator();
            if (ImGui::BeginTable("##RemoteTbl", 2, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("Nome", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Tamanho", ImGuiTableColumnFlags_WidthFixed, 92.0f);
                ImGui::TableHeadersRow();

                for (int i = 0; i < static_cast<int>(rEntries.size()); ++i) {
                    const auto& it = rEntries[i];
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    std::string lbl = (it.is_dir ? "[DIR] " : "      ") + it.name + "##rf" + std::to_string(i);
                    bool sel = (m_remote_sel == i);
                    if (ImGui::Selectable(lbl.c_str(), sel, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick)) {
                        m_remote_sel = i;
                        if (ImGui::IsMouseDoubleClicked(0) && it.is_dir) {
                            RequestRemoteDir(it.path);
                            break;
                        }
                    }
                    ImGui::TableSetColumnIndex(1);
                    if (it.is_dir) ImGui::TextDisabled("Pasta");
                    else ImGui::TextUnformatted(FormatBytes(it.size).c_str());
                }
                ImGui::EndTable();
            }
            ImGui::EndChild();

            // =================== BARRA DE ACOES ===================
            ImGui::Spacing();
            bool hasLocalFile = (m_local_sel >= 0 && m_local_sel < static_cast<int>(m_local_entries.size()) && !m_local_entries[m_local_sel].is_dir);
            bool hasRemoteFile = (m_remote_sel >= 0 && m_remote_sel < static_cast<int>(rEntries.size()) && !rEntries[m_remote_sel].is_dir);
            bool hasRemoteAny = (m_remote_sel >= 0 && m_remote_sel < static_cast<int>(rEntries.size()));
            bool busy = ulAct || dlAct;

            ImGui::BeginDisabled(!hasLocalFile || rPath.empty() || busy);
            if (ImGui::Button("Copiar -> Remoto", ImVec2(148, 34))) {
                StartUpload(m_local_entries[m_local_sel], rPath, false);
            }
            ImGui::SameLine();
            if (ImGui::Button("Mover -> Remoto", ImVec2(148, 34))) {
                StartUpload(m_local_entries[m_local_sel], rPath, true);
            }
            ImGui::EndDisabled();

            ImGui::SameLine();
            ImGui::TextDisabled("|");
            ImGui::SameLine();

            ImGui::BeginDisabled(!hasRemoteFile || busy);
            if (ImGui::Button("<- Baixar Local", ImVec2(142, 34))) {
                StartDownload(rEntries[m_remote_sel], false);
            }
            ImGui::SameLine();
            if (ImGui::Button("<- Mover Local", ImVec2(142, 34))) {
                StartDownload(rEntries[m_remote_sel], true);
            }
            ImGui::EndDisabled();

            ImGui::SameLine();
            ImGui::TextDisabled("|");
            ImGui::SameLine();

            ImGui::BeginDisabled(!hasRemoteAny || busy);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.65f, 0.18f, 0.20f, 1.0f));
            if (ImGui::Button("Excluir Remoto", ImVec2(126, 34))) {
                m_delete_confirm_path = rEntries[m_remote_sel].path;
                m_delete_confirm_name = rEntries[m_remote_sel].name;
                ImGui::OpenPopup("ConfirmarExclusaoRemota");
            }
            ImGui::PopStyleColor();
            ImGui::EndDisabled();

            if (ImGui::BeginPopupModal("ConfirmarExclusaoRemota", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::Text("Excluir permanentemente no PC remoto?\n%s", m_delete_confirm_name.c_str());
                ImGui::Spacing();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.18f, 0.20f, 1.0f));
                if (ImGui::Button("Sim, Excluir", ImVec2(120, 32))) {
                    webrtc_pipeline::SendFileText(json({
                        {"cmd", "delete"}, {"path", m_delete_confirm_path}, {"req_id", "del"}
                    }).dump());
                    ImGui::CloseCurrentPopup();
                }
                ImGui::PopStyleColor();
                ImGui::SameLine();
                if (ImGui::Button("Cancelar", ImVec2(100, 32))) ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }

            if (ulAct) {
                float frac = (ulTotal > 0) ? static_cast<float>(ulSent) / static_cast<float>(ulTotal) : 0.0f;
                char ov[160];
                snprintf(ov, sizeof(ov), "Enviando %s... %s / %s (%.0f%%)",
                         ulName.c_str(), FormatBytes(ulSent).c_str(), FormatBytes(ulTotal).c_str(), frac * 100.0f);
                ImGui::ProgressBar(frac, ImVec2(-1, 24), ov);
            } else if (dlAct) {
                float frac = (dlTotal > 0) ? static_cast<float>(dlGot) / static_cast<float>(dlTotal) : 0.0f;
                char ov[160];
                snprintf(ov, sizeof(ov), "Baixando %s... %s / %s (%.0f%%)",
                         dlName.c_str(), FormatBytes(dlGot).c_str(), FormatBytes(dlTotal).c_str(), frac * 100.0f);
                ImGui::ProgressBar(frac, ImVec2(-1, 24), ov);
            }

            ImGui::End();
        }

    private:
        void RefreshLocal() {
            m_local_entries.clear();
            m_local_sel = -1;
            try {
                fs::path dir(Utf8ToWide(m_local_path));
                std::error_code ec;
                for (const auto& it : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
                    std::error_code ec2;
                    bool is_dir = it.is_directory(ec2);
                    uint64_t sz = is_dir ? 0 : it.file_size(ec2);
                    if (ec2) sz = 0;
                    m_local_entries.push_back({
                        WideToUtf8(it.path().filename().wstring()),
                        WideToUtf8(it.path().wstring()),
                        is_dir, sz
                    });
                }
                std::sort(m_local_entries.begin(), m_local_entries.end(), [](const FileItem& a, const FileItem& b) {
                    if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
                    std::string na = a.name, nb = b.name;
                    std::transform(na.begin(), na.end(), na.begin(), ::tolower);
                    std::transform(nb.begin(), nb.end(), nb.begin(), ::tolower);
                    return na < nb;
                });
            } catch (...) {}
        }

        void RequestRemoteDir(const std::string& path = "") {
            std::string target = path;
            if (target.empty()) {
                std::lock_guard<std::mutex> lock(m_mutex);
                target = m_remote_path;
            }
            webrtc_pipeline::SendFileText(json({ {"cmd", "list_dir"}, {"path", target} }).dump());
        }

        void StartUpload(const FileItem& local_item, const std::string& remote_dir, bool move_delete_local) {
            m_cancel_upload = true;
            if (m_upload_thread.joinable()) m_upload_thread.join();
            m_cancel_upload = false;
            m_upload_ready_state = 0;

            fs::path remote_dst = fs::path(Utf8ToWide(remote_dir)) / fs::path(Utf8ToWide(local_item.name));
            std::string remote_dst_utf8 = WideToUtf8(remote_dst.wstring());

            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_ul_active = true;
                m_ul_filename = local_item.name;
                m_ul_local_src = local_item.path;
                m_ul_move_delete_local = move_delete_local;
                m_ul_sent = 0;
                m_ul_total = local_item.size;
            }

            m_upload_thread = std::thread([this, local_item, remote_dst_utf8]() {
                std::ifstream f(fs::path(Utf8ToWide(local_item.path)), std::ios::binary);
                if (!f.is_open()) {
                    { std::lock_guard<std::mutex> lock(m_mutex); m_ul_active = false; }
                    AddToast("Nao foi possivel ler arquivo local: " + local_item.name, true);
                    return;
                }

                webrtc_pipeline::SendFileText(json({
                    {"cmd", "upload_begin"}, {"path", remote_dst_utf8},
                    {"size", local_item.size}, {"req_id", "ul"}
                }).dump());

                // Aguarda confirmacao upload_ready do Host (ate 4s)
                for (int i = 0; i < 400 && !m_cancel_upload && m_upload_ready_state == 0; ++i) Sleep(10);
                if (m_upload_ready_state != 1 || m_cancel_upload) {
                    { std::lock_guard<std::mutex> lock(m_mutex); m_ul_active = false; }
                    return;
                }

                constexpr size_t kChunk = 32768;
                std::vector<uint8_t> buf(kChunk);
                while (!m_cancel_upload && f && webrtc_pipeline::IsFileChannelOpen()) {
                    while (!m_cancel_upload && webrtc_pipeline::IsFileChannelOpen() &&
                           webrtc_pipeline::GetFileBufferedAmount() > 524288) {
                        Sleep(4);
                    }
                    if (m_cancel_upload || !webrtc_pipeline::IsFileChannelOpen()) break;

                    f.read(reinterpret_cast<char*>(buf.data()), kChunk);
                    std::streamsize got = f.gcount();
                    if (got <= 0) break;

                    if (!webrtc_pipeline::SendFileBinary(buf.data(), static_cast<size_t>(got))) break;
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_ul_sent += static_cast<uint64_t>(got);
                }
                f.close();
                webrtc_pipeline::SendFileText(json({ {"cmd", "upload_end"}, {"req_id", "ul"} }).dump());
            });
        }

        void StartDownload(const FileItem& remote_item, bool move_delete_remote) {
            webrtc_pipeline::SendFileText(json({
                {"cmd", "download_req"},
                {"path", remote_item.path},
                {"req_id", "dl"},
                {"delete_after", move_delete_remote}
            }).dump());
        }

        std::mutex m_mutex;
        std::string m_local_path;
        std::vector<FileItem> m_local_entries;
        std::vector<std::string> m_local_drives;
        std::map<std::string, std::string> m_local_shortcuts;
        int m_local_sel = -1;

        std::string m_remote_path;
        std::vector<FileItem> m_remote_entries;
        std::vector<std::string> m_remote_drives;
        std::map<std::string, std::string> m_remote_shortcuts;
        int m_remote_sel = -1;

        bool m_ul_active = false;
        bool m_ul_move_delete_local = false;
        std::string m_ul_filename;
        std::string m_ul_local_src;
        uint64_t m_ul_sent = 0, m_ul_total = 0;
        std::atomic<int> m_upload_ready_state{ 0 };
        std::atomic<bool> m_cancel_upload{ false };
        std::thread m_upload_thread;

        bool m_dl_active = false;
        std::ofstream m_dl_file;
        std::string m_dl_filename;
        uint64_t m_dl_expected = 0, m_dl_received = 0;

        char m_mkdir_buf[128] = "";
        std::string m_delete_confirm_path;
        std::string m_delete_confirm_name;

        std::mutex m_toast_mutex;
        std::deque<ToastNotice> m_toasts;
    };
}
