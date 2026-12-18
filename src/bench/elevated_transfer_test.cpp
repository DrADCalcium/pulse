#include "../ops/elevated_transfer.h"
#include <shlobj.h>
#include <shellapi.h>
#include <aclapi.h>
#include <vector>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace {
template<class Check>
bool WithDeniedDirectoryRights(const std::filesystem::path& directory, DWORD rights, Check check) {
    if (!rights) return check();
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD bytes = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    std::vector<BYTE> storage(bytes);
    const BOOL queried = GetTokenInformation(token, TokenUser, storage.data(), bytes, &bytes);
    CloseHandle(token);
    if (!queried) return false;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PACL original = nullptr;
    if (GetNamedSecurityInfoW(directory.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                             nullptr, nullptr, &original, nullptr, &descriptor) != ERROR_SUCCESS) return false;
    struct RestoreAcl {
        const std::filesystem::path& directory;
        PSECURITY_DESCRIPTOR descriptor;
        PACL original;
        ~RestoreAcl() {
            SetNamedSecurityInfoW(const_cast<LPWSTR>(directory.c_str()), SE_FILE_OBJECT,
                                 DACL_SECURITY_INFORMATION, nullptr, nullptr, original, nullptr);
            LocalFree(descriptor);
        }
    } restore{directory, descriptor, original};
    EXPLICIT_ACCESSW entry{};
    entry.grfAccessPermissions = rights;
    entry.grfAccessMode = DENY_ACCESS;
    entry.grfInheritance = NO_INHERITANCE;
    entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    entry.Trustee.TrusteeType = TRUSTEE_IS_USER;
    entry.Trustee.ptstrName = reinterpret_cast<LPWSTR>(reinterpret_cast<TOKEN_USER*>(storage.data())->User.Sid);
    PACL denied = nullptr;
    if (SetEntriesInAclW(1, &entry, original, &denied) != ERROR_SUCCESS) return false;
    const DWORD applied = SetNamedSecurityInfoW(const_cast<LPWSTR>(directory.c_str()), SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION, nullptr, nullptr, denied, nullptr);
    LocalFree(denied);
    if (applied != ERROR_SUCCESS) return false;
    return check();
}

bool CopyAuthorizationProperties(const std::filesystem::path& source, const std::filesystem::path& target) {
    namespace fs = std::filesystem;
    using pulse::ops::NeedsShellTransfer;
    std::vector<std::wstring> files, folders;
    for (unsigned i = 0; i < 18; ++i) {
        const auto file = source / (L"file-" + std::to_wstring(i));
        { std::ofstream out(file); out << i; if (!out) return false; }
        files.push_back(file.wstring());
        const auto dir = source / (L"dir-" + std::to_wstring(i));
        if (!fs::create_directory(dir)) return false;
        folders.push_back(dir.wstring());
        if (!fs::create_directory(target / dir.filename())) return false;
    }
    const auto absent = (target / L"absent").wstring();
    const auto renamed = std::wstring(L"new-unmerged-folder");
    unsigned scenarios = 0;
    const DWORD masks[]{0, FILE_ADD_FILE, FILE_ADD_SUBDIRECTORY, FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY};
    for (const DWORD denied : masks) {
        if (!WithDeniedDirectoryRights(target, denied, [&] {
            for (const size_t count : {1u, 15u, 16u, 18u}) {
                const std::vector<std::wstring> selected(files.begin(), files.begin() + count);
                const std::vector<std::wstring> merged(folders.begin(), folders.begin() + count);
                auto mixed = selected;
                mixed.back() = folders.front();
                const auto needs = [&](const auto& from, const auto& where, DWORD expected, const auto& name) {
                    ++scenarios;
                    const bool required = (denied & expected) != 0;
                    return NeedsShellTransfer(from, where, false, name) == required &&
                        NeedsShellTransfer(from, where, true, name) == required;
                };
                const std::wstring no_rename;
                if (!needs(selected, target.wstring(), FILE_ADD_FILE, no_rename) ||
                    !needs(merged, target.wstring(), 0, no_rename) ||
                    !needs(merged, target.wstring(), FILE_ADD_SUBDIRECTORY, renamed) ||
                    !needs(mixed, target.wstring(), count > 1 ? FILE_ADD_FILE : 0, no_rename) ||
                    !needs(selected, absent, FILE_ADD_SUBDIRECTORY, no_rename))
                    return false;
            }
            return true;
        })) {
            std::cerr << "copy ACL property failed: denied=" << denied << " scenario=" << scenarios << '\n';
            return false;
        }
    }
    std::cout << "[INFO] copy and move ACL scenarios per operation=" << scenarios << '\n';
    const bool protected_source = WithDeniedDirectoryRights(source, FILE_DELETE_CHILD, [&] {
        return WithDeniedDirectoryRights(files.back(), DELETE, [&] {
            return !NeedsShellTransfer(files, target.wstring(), false) &&
                NeedsShellTransfer(files, target.wstring(), true);
        });
    });
    return scenarios == 80 && protected_source && fs::is_empty(source / L"dir-0") && !fs::exists(absent);
}
}

int wmain() {
    using namespace pulse::ops;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(initialized)) return 2;
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        std::cout << (ok ? "[PASS] " : "[FAIL] ") << name << '\n';
        if (!ok) ++failures;
    };
    wchar_t temporary[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, temporary)) { CoUninitialize(); return 2; }
    const auto root = std::filesystem::path(temporary) /
        (L"pulse_shell_transfer_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64()));
    try {
        const auto source = root / L"source";
        const auto copied = root / L"copied";
        const auto moved = root / L"moved";
        std::filesystem::create_directories(source);
        std::filesystem::create_directories(copied);
        std::filesystem::create_directories(moved);
        const auto denied = root / L"probe_only";
        std::filesystem::create_directories(denied);
        check(WithDeniedDirectoryRights(denied, FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY, [&] {
            return TargetNeedsElevation(denied.wstring()) &&
                   TargetNeedsElevation((denied / L"absent" / L"nested").wstring());
        }), "read-only access probe detects denied directory and missing descendants");
        check(CopyAuthorizationProperties(source, denied), "copy and move access checks cover both endpoints, merges and batch boundaries");
        const auto file = source / L"sample.txt";
        { std::ofstream output(file); output << "shell transfer regression"; }
        check(!TargetNeedsElevation(copied.wstring()), "writable temporary destination probe");
        check(!NeedsShellTransfer({file.wstring()}, moved.wstring(), true), "ordinary move access probe");
        std::atomic<bool> cancel{true};
        auto result = TransferWithShell({file.wstring()}, copied.wstring(), false, nullptr, cancel);
        check(result.cancelled && result.sources.empty() && !std::filesystem::exists(copied / file.filename()), "pre-cancel executes nothing");
        cancel = false;
        result = TransferWithShell({file.wstring()}, copied.wstring(), false, nullptr, cancel);
        check(SUCCEEDED(result.hr) && !result.cancelled && result.sources.size() == 1 &&
              result.destinations.size() == 1 && std::filesystem::exists(file) &&
              std::filesystem::exists(copied / file.filename()), "copy reports actual successful paths");
        result = TransferWithShell({file.wstring()}, copied.wstring(), false, nullptr, cancel,
                                   ShellCollisionPolicy::KeepBoth);
        check(SUCCEEDED(result.hr) && result.destinations.size() == 1 &&
              std::filesystem::path(result.destinations.front()).filename() != file.filename() &&
              std::filesystem::exists(result.destinations.front()) && !result.undo_safe,
              "keep-both reports renamed destination without overwrite");
        result = TransferWithShell({file.wstring()}, moved.wstring(), false, nullptr, cancel,
            ShellCollisionPolicy::System, [&](const std::wstring&, float) { cancel = true; });
        check(result.cancelled && result.sources.empty() && !std::filesystem::exists(moved / file.filename()),
              "progress cancellation prevents transfer");
        cancel = false;
        result = TransferWithShell({file.wstring()}, moved.wstring(), true, nullptr, cancel);
        const bool move_ok = SUCCEEDED(result.hr) && !result.cancelled && result.sources.size() == 1 &&
            result.destinations.size() == 1 && !std::filesystem::exists(file) &&
            std::filesystem::exists(moved / file.filename());
        if (!move_ok) {
            std::cerr << "move diagnostics: hr=0x" << std::hex << static_cast<unsigned long>(result.hr)
                      << std::dec << " cancelled=" << result.cancelled << " mutated=" << result.mutated
                      << " sources=" << result.sources.size() << " destinations=" << result.destinations.size()
                      << " source_exists=" << std::filesystem::exists(file)
                      << " destination_exists=" << std::filesystem::exists(moved / file.filename()) << '\n';
        }
        check(move_ok, "move reports actual successful paths");
        check((ShellTransferFlags(ShellCollisionPolicy::System) & FOF_NOCONFIRMATION) == 0,
              "system collisions never silently overwrite");
        check((ShellTransferFlags(ShellCollisionPolicy::System) & FOFX_SHOWELEVATIONPROMPT) != 0,
              "shell elevation prompt enabled");
        check((ShellTransferFlags(ShellCollisionPolicy::KeepBoth) & FOF_RENAMEONCOLLISION) != 0,
              "keep-both requests collision rename");
        check((ShellTransferFlags(ShellCollisionPolicy::Replace) & FOF_NOCONFIRMATION) != 0,
              "explicit replace preserves request policy");
        const DWORD interactive_flags = ShellTransferFlags(ShellCollisionPolicy::System, true);
        check((interactive_flags & (FOF_SILENT | FOF_NOERRORUI)) == 0,
              "interactive explorer flags allow native shell progress and error UI");
        check((interactive_flags & FOF_ALLOWUNDO) != 0 &&
              (interactive_flags & FOFX_SHOWELEVATIONPROMPT) != 0,
              "interactive explorer flags preserve undo and UAC prompt");

        const auto interactive_src_dir = root / L"interactive_folder";
        const auto interactive_dst_dir = root / L"interactive_dest";
        std::filesystem::create_directories(interactive_src_dir / L"nested");
        std::filesystem::create_directories(interactive_dst_dir);
        {
            std::ofstream out(interactive_src_dir / L"nested" / L"item.txt", std::ios::binary);
            out << "explorer folder copy";
        }
        const auto folder_copy = TransferWithShell(
            {interactive_src_dir.wstring()},
            interactive_dst_dir.wstring(),
            false,
            nullptr,
            cancel,
            ShellCollisionPolicy::System,
            {},
            true);
        std::string copied_text;
        {
            std::ifstream in(interactive_dst_dir / L"interactive_folder" / L"nested" / L"item.txt", std::ios::binary);
            copied_text.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        }
        check(folder_copy.hr == S_OK && folder_copy.mutated && folder_copy.ui_shown &&
              copied_text == "explorer folder copy",
              "interactive explorer copy copies folders recursively without silent flag");

        const auto rename_src = root / L"rename_src.txt";
        {
            std::ofstream out(rename_src, std::ios::binary);
            out << "explorer rename move";
        }
        const auto rename_move = TransferWithShell(
            {rename_src.wstring()},
            interactive_dst_dir.wstring(),
            true,
            nullptr,
            cancel,
            ShellCollisionPolicy::System,
            {},
            true,
            L"renamed_dest.txt");
        std::string renamed_text;
        {
            std::ifstream in(interactive_dst_dir / L"renamed_dest.txt", std::ios::binary);
            renamed_text.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        }
        check(rename_move.hr == S_OK && rename_move.mutated && rename_move.ui_shown &&
              !std::filesystem::exists(rename_src) &&
              renamed_text == "explorer rename move",
              "interactive explorer move supports target filename rename");

        const auto same_keep = TransferWithShell(
            {(interactive_dst_dir / L"renamed_dest.txt").wstring()},
            interactive_dst_dir.wstring(),
            false,
            nullptr,
            cancel,
            ShellCollisionPolicy::KeepBoth,
            {},
            true);
        check(same_keep.hr == S_OK && same_keep.mutated && same_keep.ui_shown &&
              same_keep.destinations.size() == 1 &&
              std::filesystem::exists(same_keep.destinations.front()) &&
              std::filesystem::path(same_keep.destinations.front()).filename() != L"renamed_dest.txt",
              "interactive explorer same-folder keep-both copy creates renamed copy");

        std::filesystem::remove_all(root);
    } catch (const std::exception& error) {
        std::cerr << "[FAIL] " << error.what() << '\n';
        ++failures;
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
    CoUninitialize();
    return failures ? 1 : 0;
}
