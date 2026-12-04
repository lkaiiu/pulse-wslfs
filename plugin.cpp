// WSL 文件系统 — 把本机 WSL 发行版挂成 Pulse 虚拟文件系统。
//
// 设计要点：
//   * 发行版列表每次激活时从注册表 Lxss 现读，不写死任何名字
//   * 每个发行版一个 pulse.vfs 挂载，display_name 用发行版原名
//   * list_dir 走 \\wsl.localhost\<发行版> 的 Win32 访问
#include <pulse/app.hpp>
#include <pulse/client.hpp>
#include <pulse/kit.hpp>

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace pulse::sdk;

namespace {

// 临时诊断：OnStart 的真实结果写进 %TEMP%\pulse-wsl-diag.txt，验证后删除。
void Diag(const std::string& line) {
    wchar_t tmp[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, tmp) == 0) return;
    std::wstring path = std::wstring(tmp) + L"pulse-wsl-diag.txt";
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"a") == 0 && file) {
        std::fputs(line.c_str(), file);
        std::fputc('\n', file);
        std::fclose(file);
    }
}

// ---------------------------------------------------------------- 编码 --

std::wstring Widen(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string Narrow(const std::wstring& s) {
    if (s.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

// mount_id 只允许 ASCII [A-Za-z0-9._-]，1..64 字节。
std::string MakeMountId(const std::string& name) {
    std::string id;
    id.reserve(name.size());
    for (char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '.' || c == '_' || c == '-';
        id.push_back(ok ? c : '_');
    }
    while (!id.empty() && id.front() == '.') id.erase(id.begin());
    if (id.empty()) id = "distro";
    if (id.size() > 64) id.resize(64);
    return id;
}

int64_t ToUnixMs(const FILETIME& ft) {
    ULARGE_INTEGER u{};
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    if (u.QuadPart == 0) return 0;
    const int64_t ms = static_cast<int64_t>(u.QuadPart / 10000ULL) - 11644473600000LL;
    return ms > 0 ? ms : 0;
}

// ---------------------------------------------------------------- 发行版 --

struct Distro {
    std::string name;          // UTF-8，界面显示用原名
    std::wstring wname;        // UTF-16，拼 UNC 路径用
    std::wstring base_path;    // 发行版目录，例如 D:\KiriData\kiri
    std::wstring vhd_name;     // 虚拟盘文件名，例如 ext4.vhdx
    uint32_t version = 2;
};

// Docker Desktop 一类的内部发行版，默认不展示。
bool IsInternalDistro(const std::string& name) {
    return name.rfind("docker-desktop", 0) == 0 || name.rfind("podman-", 0) == 0 || name == "PodmanDistro";
}

std::vector<Distro> ReadLxssDistros() {
    std::vector<Distro> out;
    HKEY root = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss", 0, KEY_READ,
                      &root) != ERROR_SUCCESS)
        return out;

    for (DWORD index = 0;; ++index) {
        wchar_t sub[256];
        DWORD sub_len = static_cast<DWORD>(sizeof(sub) / sizeof(wchar_t));
        if (RegEnumKeyExW(root, index, sub, &sub_len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;

        HKEY key = nullptr;
        if (RegOpenKeyExW(root, sub, 0, KEY_READ, &key) != ERROR_SUCCESS) continue;

        wchar_t display[512];
        DWORD display_len = sizeof(display);
        DWORD type = 0;
        if (RegQueryValueExW(key, L"DistributionName", nullptr, &type, reinterpret_cast<LPBYTE>(display),
                             &display_len) == ERROR_SUCCESS) {
            size_t count = display_len / sizeof(wchar_t);
            if (count >= std::size(display)) count = std::size(display) - 1;
            display[count] = L'\0';

            Distro d;
            d.wname = display;
            d.name = Narrow(d.wname);
            DWORD version = 2;
            DWORD version_len = sizeof(version);
            if (RegQueryValueExW(key, L"Version", nullptr, nullptr, reinterpret_cast<LPBYTE>(&version),
                                 &version_len) == ERROR_SUCCESS)
                d.version = version;
            wchar_t base_path[1024];
            DWORD base_len = sizeof(base_path);
            if (RegQueryValueExW(key, L"BasePath", nullptr, nullptr, reinterpret_cast<LPBYTE>(base_path),
                                 &base_len) == ERROR_SUCCESS) {
                size_t n = base_len / sizeof(wchar_t);
                if (n >= std::size(base_path)) n = std::size(base_path) - 1;
                base_path[n] = 0;
                d.base_path = base_path;
            }
            wchar_t vhd[256];
            DWORD vhd_len = sizeof(vhd);
            if (RegQueryValueExW(key, L"VhdFileName", nullptr, nullptr, reinterpret_cast<LPBYTE>(vhd),
                                 &vhd_len) == ERROR_SUCCESS) {
                size_t n = vhd_len / sizeof(wchar_t);
                if (n >= std::size(vhd)) n = std::size(vhd) - 1;
                vhd[n] = 0;
                d.vhd_name = vhd;
            }
            if (!d.name.empty()) out.push_back(std::move(d));
        }
        RegCloseKey(key);
    }
    RegCloseKey(root);
    return out;
}

// ---------------------------------------------------------------- 路径 --

std::wstring UncPath(const std::wstring& distro, std::string_view rel) {
    std::wstring path = L"\\\\wsl.localhost\\";
    path += distro;
    path += L"\\";
    const std::wstring rel_w = Widen(rel);
    for (wchar_t c : rel_w) path.push_back(c == L'/' ? L'\\' : c);
    return path;
}


// 统一成小写绝对路径，用于 vhdx 路径比对。
std::wstring NormalizePath(const std::wstring& wide) {
    if (wide.empty()) return {};
    const std::wstring bs(1, static_cast<wchar_t>(0x5C));
    const std::wstring prefix = bs + bs + L"?";  // \?
    std::wstring input = wide;
    // 宿主给的是长路径形态，先剥掉前缀再统一比较
    if (input.rfind(prefix + bs + L"UNC" + bs, 0) == 0) {
        input = bs + bs + input.substr(prefix.size() + 5);  // \server\share\...
    } else if (input.rfind(prefix + bs, 0) == 0) {
        input = input.substr(prefix.size() + 1);            // D:\...
    }
    wchar_t full[32768]{};
    const DWORD len = GetFullPathNameW(input.c_str(), static_cast<DWORD>(std::size(full)), full, nullptr);
    std::wstring out = (len > 0 && len < std::size(full)) ? std::wstring(full, len) : input;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return out;
}

std::wstring NormalizePath(const std::string& utf8) { return NormalizePath(Widen(utf8)); }

// ---------------------------------------------------------------- 复制 --

bool IsDirPath(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::wstring LeafName(const std::wstring& path) {
    size_t end = path.size();
    while (end > 0 && (path[end - 1] == 0x5C || path[end - 1] == L'/')) --end;
    if (end == 0) return {};
    const size_t begin = path.rfind(0x5C, end - 1);
    return begin == std::wstring::npos ? path.substr(0, end) : path.substr(begin + 1, end - begin - 1);
}

// CopyFileW 会把 NTFS 备用数据流（如 WPS 的 :WPSSyncID）一起搬过去，
// 而 ext4 没有 ADS 概念，9P 会把它写成 "<名字>:<流名>" 这样的独立文件。
// 这里只复制默认流，避免往 WSL 里多塞文件。
bool CopyDefaultStream(const std::wstring& src, const std::wstring& dst) {
    HANDLE in = CreateFileW(src.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (in == INVALID_HANDLE_VALUE) return false;
    HANDLE out = CreateFileW(dst.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        CloseHandle(in);
        return false;
    }
    std::vector<char> buffer(1u << 20);
    bool ok = true;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(in, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr)) {
            ok = false;
            break;
        }
        if (got == 0) break;
        DWORD put = 0;
        if (!WriteFile(out, buffer.data(), got, &put, nullptr) || put != got) {
            ok = false;
            break;
        }
    }
    CloseHandle(in);
    CloseHandle(out);
    return ok;
}

// 递归复制（文件或目录树）。返回 false 时 error 写明原因。
bool CopyTree(const std::wstring& src, const std::wstring& dst, const VfsOperation& op,
              uint64_t& done_items, std::string& error) {
    if (op.Cancelled()) return false;
    if (IsDirPath(src)) {
        if (!CreateDirectoryW(dst.c_str(), nullptr)) {
            const DWORD code = GetLastError();
            if (code != ERROR_ALREADY_EXISTS) {
                error = "cannot create directory (error " + std::to_string(code) + ")";
                return false;
            }
        }
        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileExW((src + std::wstring(1, 0x5C) + L"*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch,
                                       nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (find == INVALID_HANDLE_VALUE) {
            const DWORD code = GetLastError();
            if (code == ERROR_FILE_NOT_FOUND || code == ERROR_NO_MORE_FILES) return true;
            error = "cannot list directory (error " + std::to_string(code) + ")";
            return false;
        }
        bool ok = true;
        do {
            if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) continue;
            if (!CopyTree(src + L"\\" + data.cFileName, dst + L"\\" + data.cFileName, op, done_items, error)) {
                ok = false;
                break;
            }
        } while (FindNextFileW(find, &data));
        FindClose(find);
        return ok;
    }
    if (op.Cancelled()) return false;
    if (!CopyDefaultStream(src, dst)) {
        error = "copy failed (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    ++done_items;
    op.Progress(0, 0, done_items, 0, Narrow(LeafName(dst)));
    return true;
}

void DeleteTree(const std::wstring& path) {
    if (!IsDirPath(path)) {
        DeleteFileW(path.c_str());
        return;
    }
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileExW((path + std::wstring(1, 0x5C) + L"*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch,
                                   nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) continue;
            DeleteTree(path + L"\\" + data.cFileName);
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    RemoveDirectoryW(path.c_str());
}

}  // namespace

// ---------------------------------------------------------------- App --

class WslFilesystem : public App {
public:
    using App::App;

    LocalText Name() const override { return Tr("WSL 文件系统", "WSL 檔案系統", "WSL filesystem"); }

    PulseStatus OnStart() override {
        Diag("=== OnStart ===");
        auto vfs = VfsClient::TryQuery(HostApi());
        if (!vfs) {
            Diag("vfs unavailable");
            return PULSE_ERROR_UNAVAILABLE;
        }
        Diag("vfs ok");
        vfs_ = std::move(*vfs);

        RegisterDistros();
        Diag("mounts=" + std::to_string(mounts_.size()));
        RegisterVhdColumns();
        FollowCurrentFolder();

        // 兜底入口：没有发行版时也要有条命令，告诉用户为什么点不出东西。
        if (mounts_.empty()) {
            const auto status = Command("refresh", Tr("重新扫描 WSL 发行版", "重新掃描 WSL 發行版", "Rescan WSL distributions"))
                .Icon("refresh")
                .Anything(0, 4096)
                .Background()
                .Toolbar()
                .Run([this](const Selection&) {
                    Toast(Text(Tr("未检测到 WSL 发行版", "未偵測到 WSL 發行版", "No WSL distribution found")),
                          Tone::Warning);
                });
            Diag("fallback command status=" + std::to_string(status));
        }

        // .vhdx 双击的落点：属于已注册发行版就进对应目录，否则交回系统默认。
        (void)Command("open-vhdx", Tr("打开对应的 WSL 发行版", "開啟對應的 WSL 發行版", "Open its WSL distribution"))
            .Icon("disk")
            .Files(1, 1)
            .Extensions(std::vector<std::string>{".vhdx"})
            .Group(Name())
            .Run([this](const Selection& selection) { OpenVhdx(selection); });

        // 最浅入口：状态栏常驻项，窗口底部一直可见，点一下打开。
        if (!mounts_.empty()) {
            StatusItem item;
            item.id = "wsl";
            item.text = Text(Tr("WSL 发行版", "WSL 發行版", "WSL distros"));
            item.icon = "disk";
            std::string names;
            for (const auto& m : mounts_) {
                if (!names.empty()) names += ", ";
                names += m->distro_name;
            }
            item.tooltip = Text(Tr("WSL 发行版：", "WSL 發行版：", "WSL distributions: ")) + names;
            item.on_click = [this] { ChooseDistro(); };
            Diag("status item status=" + std::to_string(AddStatusItem(item)));
        }

        // 主入口：设置 → 增强包 → 本插件。不受当前视图和选择影响。
        for (const auto& m : mounts_) {
            const std::string id = m->mount_id;
            (void)OnSettingsCommand("settings.open." + id, [this, id] { OpenMount(id); });
        }
        const auto page_status =
            SettingsPage({Name(), [this] { return SettingsTree(); }, {{"show_column", "true"}}, {}});
        Diag("settings page status=" + std::to_string(page_status));
        return page_status;
    }

    void OnStop() override {
        context_sub_.Reset();
        distro_column_.reset();
        context_ = {};
        mounts_.clear();
    }

private:
    struct Mount {
        std::string mount_id;
        std::string distro_name;
        std::wstring wname;
        std::wstring vhd_path;  // 该发行版的虚拟盘，用于 .vhdx 双击匹配
        uint32_t version = 2;
        VfsClient::MountHandle handle;
    };

    void RegisterDistros() {
        mounts_.clear();
        auto distros = ReadLxssDistros();
        Diag("distros=" + std::to_string(distros.size()));

        std::vector<std::string> used_id;
        for (const auto& d : distros) {
            Diag("  found: " + d.name + " v" + std::to_string(d.version) +
                 (IsInternalDistro(d.name) ? " (internal, skipped)" : ""));
            if (IsInternalDistro(d.name)) continue;

            std::string id = MakeMountId(d.name);
            while (std::find(used_id.begin(), used_id.end(), id) != used_id.end()) id += "_";
            used_id.push_back(id);

            VfsProviderCallbacks callbacks;
            callbacks.capabilities = PULSE_VFS_CAP_LIST_DIR | PULSE_VFS_CAP_STAT | PULSE_VFS_CAP_EXTRACT_FILE |
                                     PULSE_VFS_CAP_EXTRACT_ITEMS | PULSE_VFS_CAP_MODIFY;
            callbacks.icon_glyph = "icon:disk";
            const std::wstring wname = d.wname;
            callbacks.list_dir = [wname](std::string_view rel_path,
                                         const std::function<bool(const VfsEntryData&)>& emit,
                                         const std::function<bool()>& cancelled) {
                return ListDir(wname, rel_path, emit, cancelled);
            };
            callbacks.stat = [wname](std::string_view rel_path, VfsEntryData& out_entry,
                                     const std::function<bool()>& cancelled) -> PulseStatus {
                if (cancelled && cancelled()) return PULSE_ERROR_STATE;
                const std::wstring path = UncPath(wname, rel_path);
                WIN32_FILE_ATTRIBUTE_DATA info{};
                if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) return PULSE_ERROR_STATE;
                out_entry.name = Narrow(LeafName(path));
                const bool dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                out_entry.flags = dir ? PULSE_VFS_ENTRY_DIRECTORY : 0u;
                out_entry.size_bytes = dir ? 0 : ((static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow);
                out_entry.modified_unix_ms = ToUnixMs(info.ftLastWriteTime);
                return PULSE_OK;
            };
            // WSL → 宿主机：宿主要求把一个虚拟文件复制到它给的临时路径（打开、拖拽用）。
            callbacks.extract_file = [wname](std::string_view rel_path, std::string_view dest_path_utf8,
                                             const std::function<bool()>& cancelled) -> PulseStatus {
                if (cancelled && cancelled()) return PULSE_ERROR_STATE;
                const std::wstring src = UncPath(wname, rel_path);
                if (IsDirPath(src)) return PULSE_ERROR_ARGUMENT;
                if (!CopyDefaultStream(src, Widen(dest_path_utf8))) {
                    Diag("extract_file fail err=" + std::to_string(GetLastError()));
                    return PULSE_ERROR_STATE;
                }
                return PULSE_OK;
            };
            // WSL → 宿主机：批量取出到目标目录（每项按自己的名字落在目标下）。
            callbacks.extract_items = [wname](const std::vector<std::string_view>& rel_paths,
                                              std::string_view dest_dir_utf8,
                                              const VfsOperation& op) -> PulseStatus {
                const std::wstring root = Widen(dest_dir_utf8);
                uint64_t done = 0;
                std::string error;
                for (const auto& rel : rel_paths) {
                    if (op.Cancelled()) return PULSE_ERROR_STATE;
                    const std::wstring src = UncPath(wname, rel);
                    if (!CopyTree(src, root + L"\\" + LeafName(src), op, done, error)) {
                        if (!error.empty()) op.Message(error);
                        Diag("extract_items fail " + error);
                        return PULSE_ERROR_STATE;
                    }
                }
                Diag("extract_items ok items=" + std::to_string(done));
                return PULSE_OK;
            };
            // 宿主机 → WSL：PUT 写入，RENAME 改名。DELETE 保持不支持——
            // 我们不是事务模型，无法提供 RESTORE，删了就回不来。
            callbacks.modify = [wname](const std::vector<VfsChange>& changes,
                                       const VfsOperation& op) -> PulseStatus {
                std::string error;
                for (const auto& change : changes) {
                    if (op.Cancelled()) return PULSE_ERROR_STATE;
                    const std::wstring target = UncPath(wname, change.rel_path);
                    switch (change.kind) {
                    case PULSE_VFS_CHANGE_PUT: {
                        const std::wstring src = Widen(change.source_path_utf8);
                        uint64_t done = 0;
                        if (!CopyTree(src, target, op, done, error)) {
                            if (!error.empty()) op.Message(error);
                            Diag("modify put fail " + error + " src=" + Narrow(src) + " dst=" + Narrow(target));
                            return PULSE_ERROR_STATE;
                        }
                        Diag("modify put ok items=" + std::to_string(done));
                        break;
                    }
                    case PULSE_VFS_CHANGE_DELETE: {
                        if (GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES) {
                            op.Message("not found");
                            return PULSE_ERROR_STATE;
                        }
                        DeleteTree(target);
                        Diag("modify delete ok " + std::string(change.rel_path));
                        break;
                    }
                    case PULSE_VFS_CHANGE_RENAME: {
                        const std::wstring dst = UncPath(wname, change.new_rel_path);
                        if (!MoveFileExW(target.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                            op.Message("rename failed");
                            return PULSE_ERROR_STATE;
                        }
                        Diag("modify rename ok");
                        break;
                    }
                    case PULSE_VFS_CHANGE_RESTORE:
                        op.Message("undo is not supported");
                        return PULSE_ERROR_UNAVAILABLE;
                    default:
                        op.Message("unsupported change");
                        return PULSE_ERROR_UNAVAILABLE;
                    }
                }
                return PULSE_OK;
            };

            auto slot = std::make_unique<Mount>();
            slot->mount_id = id;
            slot->distro_name = d.name;
            slot->wname = d.wname;
            slot->version = d.version;
            if (!d.base_path.empty() && !d.vhd_name.empty()) {
                slot->vhd_path = d.base_path;
                if (!slot->vhd_path.empty() && slot->vhd_path.back() != 0x5C) slot->vhd_path.push_back(0x5C);
                slot->vhd_path += d.vhd_name;
            }
            const auto mount_status = vfs_.RegisterProvider(id, d.name, std::move(callbacks), slot->handle);
            Diag("  mount " + id + " status=" + std::to_string(mount_status));
            if (mount_status != PULSE_OK) continue;
            mounts_.push_back(std::move(slot));
        }

        // 加发行版不往右键里塞无条件命令：右键只保留「打开对应的 WSL 发行版」，
        // 且由选中状态决定是否出现。
    }

    ModelTree SettingsTree() {
        using namespace kit;
        std::vector<ModelNode> rows;
        for (size_t i = 0; i < mounts_.size(); ++i) {
            const auto& m = mounts_[i];
            const std::string key = "distro." + m->mount_id;
            std::string detail = "WSL " + std::to_string(m->version);
            const std::string path = Narrow(m->vhd_path);
            if (!path.empty()) detail += " · " + path;
            if (i) rows.push_back(Divider(key + ".sep"));
            // 用宿主的原生设置行：标题/详情在左，控件贴右，不用自己拼 Row 挤位置。
            rows.push_back(ModelNode::SettingsRow(
                key, m->distro_name, detail,
                PrimaryButton(key + ".open", Text(Tr("打开", "開啟", "Open")),
                              "settings.open." + m->mount_id).MaxWidth(88),
                {}, false));
        }
        if (rows.empty()) {
            rows.push_back(Empty("empty", "disk",
                                 Text(Tr("没有检测到 WSL 发行版", "沒有偵測到 WSL 發行版", "No WSL distribution")),
                                 Text(Tr("装好发行版后重启 Pulse 即可。", "裝好發行版後重新啟動 Pulse 即可。",
                                         "Install one, then restart Pulse."))));
        }

        return ModelTree(Page("page", {
            Section("distros", Text(Tr("WSL 发行版", "WSL 發行版", "WSL distributions")), std::move(rows)),
            Section("column", Text(Tr("列表", "列表", "File list")), {
                SwitchRow("show_column",
                          Text(Tr("显示发行版列", "顯示發行版欄", "Show the distribution column")),
                          Text(Tr("仅当当前文件夹里有 WSL 虚拟磁盘时出现", "僅當目前資料夾裡有 WSL 虛擬磁碟時出現",
                                  "Only in folders that contain a WSL virtual disk")),
                          "show_column", {}),
            }),
            Section("about", Text(Tr("说明", "說明", "About")), {
                Body("about.body",
                     Text(Tr("每个发行版在 Pulse 里作为一个虚拟文件系统打开，可浏览、可复制出来、可粘贴进去。",
                             "每個發行版在 Pulse 裡作為一個虛擬檔案系統開啟，可瀏覽、可複製出來、可貼上進去。",
                             "Each distribution opens as a virtual filesystem: browse it, copy files out, paste files in."))),
            }),
        }));
    }

    void OpenMount(const std::string& mount_id) {
        for (const auto& m : mounts_) {
            if (m->mount_id != mount_id) continue;
            if (m->handle.Open("") != PULSE_OK)
                Toast(Text(Tr("无法打开该发行版", "無法開啟該發行版", "Cannot open this distribution")), Tone::Error);
            return;
        }
    }

    // 状态栏点击：一个发行版直接进；多个弹选择器，状态栏永远只占一格。
    // 图标角标常驻（只有命中项才画），详细信息列按文件夹出现，见 SyncDistroColumn。
    void RegisterVhdColumns() {
        auto index = std::make_shared<std::map<std::wstring, std::string>>();
        for (const auto& m : mounts_) {
            if (m->vhd_path.empty()) continue;
            (*index)[NormalizePath(m->vhd_path)] = m->distro_name;
        }
        if (index->empty()) return;
        std::shared_ptr<const std::map<std::wstring, std::string>> frozen = index;
        vhd_index_ = frozen;

        ColumnSpec badge;
        badge.id = "wslbadge";
        badge.title = Text(Tr("WSL 发行版", "WSL 發行版", "WSL distro"));
        badge.extensions = ".vhdx";
        badge.applies_to = PULSE_COLUMN_APPLIES_FILES;
        const auto badge_status = AddBadge(badge, [frozen](const ColumnItem& item) -> std::optional<BadgeIcon> {
            if (frozen->find(NormalizePath(std::string(item.path))) == frozen->end()) return std::nullopt;
            BadgeIcon icon;
            icon.icon = "disk";
            icon.tone = PULSE_COLUMN_TONE_ACCENT;
            return icon;
        });
        Diag("badge status=" + std::to_string(badge_status));
    }

    // 宿主会把注册的列加进每个详情视图的表头：常驻注册就会在无关文件夹里
    // 留一个空表头。这里只认"当前文件夹里真有某个发行版的虚拟磁盘"。
    bool KnownDistroFolder(const std::string& directory_utf8) const {
        if (directory_utf8.empty() || !vhd_index_ || vhd_index_->empty()) return false;
        std::wstring folder = NormalizePath(directory_utf8);
        while (!folder.empty() && folder.back() == 0x5C) folder.pop_back();
        if (folder.empty()) return false;
        for (const auto& entry : *vhd_index_) {
            const size_t slash = entry.first.find_last_of(0x5C);
            if (slash == std::wstring::npos || slash == 0) continue;
            if (entry.first.substr(0, slash) == folder) return true;
        }
        return false;
    }

    // 进出这类文件夹时注册/注销列；开关关掉时任何文件夹都不注册。
    void SyncDistroColumn(const std::string& directory) {
        column_dir_ = directory;
        const bool show = column_enabled_ && KnownDistroFolder(directory);
        if (show == (distro_column_ != nullptr)) return;
        if (show) RegisterDistroColumn();
        else if (distro_column_) {
            distro_column_.reset();   // 注销，宿主随即去掉表头
            Diag("column removed");
        }
    }

    void RegisterDistroColumn() {
        if (distro_column_ || !vhd_index_) return;
        ColumnsClient* columns = Columns();
        if (!columns) {
            Diag("column: pulse.columns unavailable");
            return;
        }
        ColumnSpec column;
        column.id = "distro";
        column.title = Text(Tr("WSL 发行版", "WSL 發行版", "WSL distro"));
        column.extensions = ".vhdx";
        column.width_dip = 150;
        column.applies_to = PULSE_COLUMN_APPLIES_FILES;
        const auto frozen = vhd_index_;
        auto reg = std::make_unique<ColumnsClient::Registration>();
        const PulseStatus st = columns->AddColumn(column, [frozen](const ColumnItem& item) -> std::optional<ColumnText> {
            const auto it = frozen->find(NormalizePath(std::string(item.path)));
            if (it == frozen->end()) return std::nullopt;
            ColumnText out;
            out.text = it->second;
            out.tone = PULSE_COLUMN_TONE_ACCENT;
            return out;
        }, *reg);
        Diag("column add status=" + std::to_string(st) + " dir=" + column_dir_);
        if (st == PULSE_OK) distro_column_ = std::move(reg);
    }

    // 订阅当前文件夹，列跟着目录走；设置页的开关一改也重新算。
    void FollowCurrentFolder() {
        if (auto ctx = ContextClient::TryQuery(HostApi())) {
            context_ = std::move(*ctx);
            const PulseStatus sub = context_.Subscribe(
                [this](const FolderContext& c) {
                    if (c.FolderChanged() || c.changes == 0) SyncDistroColumn(c.directory);
                },
                context_sub_);
            Diag("context subscribe status=" + std::to_string(sub));
            FolderContext now;
            if (context_.Get(now) == PULSE_OK) SyncDistroColumn(now.directory);
        } else {
            Diag("context unavailable: column stays off");
        }
        if (Settings().Available()) {
            // 回调可能不在 UI 线程，注册/注销列只能在 UI 线程做。
            Settings().OnReady([this] { (void)Post([this] { ApplyColumnSetting(); }); });
            Settings().OnChanged([this] { (void)Post([this] { ApplyColumnSetting(); }); });
        }
    }

    void ApplyColumnSetting() {
        const bool next = Settings().GetBool("show_column", true);
        if (next == column_enabled_) return;
        column_enabled_ = next;
        SyncDistroColumn(column_dir_);
    }

    // 双击/打开 .vhdx 时：匹配到发行版就跳它的目录，否则交回系统默认程序。
    void OpenVhdx(const Selection& selection) {
        if (selection.Count() != 1) return;
        const std::wstring wide = Widen(selection.First().path);
        if (wide.empty()) return;

        const std::wstring normalized = NormalizePath(wide);

        for (const auto& m : mounts_) {
            if (m->vhd_path.empty()) continue;
            if (NormalizePath(m->vhd_path) != normalized) continue;
            Diag("open-vhdx -> distro " + m->distro_name);
            OpenMount(m->mount_id);
            return;
        }
        Diag("open-vhdx -> no distro, refused");
        Toast(Text(Tr("这不是已注册 WSL 发行版的虚拟磁盘", "這不是已註冊 WSL 發行版的虛擬磁碟",
                      "This virtual disk does not belong to a registered WSL distribution")),
              Tone::Warning);
    }

    void ChooseDistro() {
        if (mounts_.empty()) {
            Toast(Text(Tr("未检测到 WSL 发行版", "未偵測到 WSL 發行版", "No WSL distribution found")), Tone::Warning);
            return;
        }
        PickerClient* pickers = Pickers();
        if (!pickers) {
            OpenMount(mounts_.front()->mount_id);
            return;
        }
        // 宿主读取 items 的时机晚于本次调用返回，数组和字符串必须活到回调结束，
        // 用 shared_ptr 让回调持有所有权，否则会随机报 ARGUMENT。
        auto rows = std::make_shared<std::vector<PulseQuickPickItem>>();
        auto ids = std::make_shared<std::vector<std::string>>();
        auto titles = std::make_shared<std::vector<std::string>>();
        rows->reserve(mounts_.size());
        ids->reserve(mounts_.size());
        titles->reserve(mounts_.size());
        for (const auto& m : mounts_) {
            ids->push_back(m->mount_id);
            titles->push_back(m->distro_name);
        }
        for (size_t i = 0; i < ids->size(); ++i) {
            PulseQuickPickItem row{};
            row.size = sizeof(row);
            row.id = View((*ids)[i]);
            row.title = View((*titles)[i]);
            row.glyph = View(std::string_view("icon:disk"));
            rows->push_back(row);
        }
        auto title = std::make_shared<std::string>(Text(Tr("选择 WSL 发行版", "選擇 WSL 發行版", "Choose a WSL distribution")));
        auto placeholder = std::make_shared<std::string>(Text(Tr("输入名字筛选", "輸入名稱篩選", "Filter by name")));
        PulseQuickPickRequest request{};
        request.size = sizeof(request);
        request.item_count = static_cast<uint32_t>(rows->size());
        request.title = View(*title);
        request.placeholder = View(*placeholder);
        request.items = rows->data();
        const auto status = pickers->QuickPick(
            request, [this, rows, ids, titles, title, placeholder](const PickerResultData& result) {
                (void)rows; (void)ids; (void)titles; (void)title; (void)placeholder;  // 延长生命周期到回调结束
                if (result.outcome != PULSE_PICKER_ACCEPTED) return;
                OpenMount(result.selected_id);
            });
        Diag("quickpick status=" + std::to_string(status));
        if (status != PULSE_OK)
            Toast(Text(Tr("选择器打不开，请再点一次", "選擇器打不開，請再點一次", "Picker unavailable, try again")),
                  Tone::Warning);
    }

    static PulseStatus ListDir(const std::wstring& wname, std::string_view rel_path,
                               const std::function<bool(const VfsEntryData&)>& emit,
                               const std::function<bool()>& cancelled) {
        std::wstring dir = UncPath(wname, rel_path);
        if (dir.empty() || dir.back() != 0x5C) dir.push_back(0x5C);
        const std::wstring pattern = dir + L"*";
        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr,
                                       FIND_FIRST_EX_LARGE_FETCH);
        if (find == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            Diag("listdir pattern_fail err=" + std::to_string(error) + " pattern=" + Narrow(pattern));
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_NO_MORE_FILES) return PULSE_OK;
            return PULSE_ERROR_STATE;
        }
        unsigned count = 0;
        do {
            if (cancelled && cancelled()) break;
            if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) continue;

            VfsEntryData entry;
            entry.name = Narrow(data.cFileName);
            if (entry.name.empty()) continue;
            const bool is_dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            entry.flags = is_dir ? PULSE_VFS_ENTRY_DIRECTORY : 0u;
            entry.size_bytes = is_dir ? 0 : ((static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow);
            entry.modified_unix_ms = ToUnixMs(data.ftLastWriteTime);
            if (is_dir && (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) entry.type_text = "link";
            if (!emit(entry)) break;
            ++count;
        } while (FindNextFileW(find, &data));
        FindClose(find);
        Diag("listdir ok rel=\"" + std::string(rel_path) + "\" entries=" + std::to_string(count));
        return PULSE_OK;
    }

    VfsClient vfs_{};
    std::vector<std::unique_ptr<Mount>> mounts_;
    std::shared_ptr<const std::map<std::wstring, std::string>> vhd_index_;  // vhdx 路径 -> 发行版名
    ContextClient context_{};
    ContextClient::Subscription context_sub_;
    // 只在当前文件夹有发行版虚拟磁盘时注册；离开就注销，表头跟着消失。
    std::unique_ptr<ColumnsClient::Registration> distro_column_;
    bool column_enabled_ = true;  // 设置页的「显示发行版列」
    std::string column_dir_;      // 最近一次判定依据的目录（UTF-8）
};

PULSE_APP(WslFilesystem)
