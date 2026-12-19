#include "host_key_dialog.h"

#include <windows.h>

#include <cstdio>
#include <string>

namespace {

bool Contains(const std::wstring& text, const wchar_t* needle) {
    return needle != nullptr && text.find(needle) != std::wstring::npos;
}

}  // namespace

int wmain() {
    sutty::ssh::HostKeyInfo key;
    key.host = L"hostkey.example";
    key.port = 2222;
    key.key_type = "ssh-ed25519";
    key.key_blob = "dialog-key-blob";

    const std::wstring text = sutty::BuildHostKeyPromptText(key);
    const std::wstring fingerprint =
        sutty::ssh::HostKeyFingerprintSha256(key.key_blob);
    const bool content = !text.empty() && Contains(text, L"hostkey.example") &&
                         Contains(text, L"2222") &&
                         Contains(text, L"ssh-ed25519") &&
                         (!fingerprint.empty() && Contains(text, fingerprint.c_str())) &&
                         Contains(text, L"仅本次运行信任") &&
                         Contains(text, L"默认按钮为“取消”") &&
                         !Contains(text, L"首次连接到此服务器");
    const bool default_cancel = (sutty::kHostKeyDialogFlags & MB_DEFBUTTON2) != 0 &&
                                (sutty::kHostKeyDialogFlags & MB_OKCANCEL) ==
                                    MB_OKCANCEL;
    const bool empty_blob_fallback =
        Contains(sutty::BuildHostKeyPromptText(sutty::ssh::HostKeyInfo{}),
                 L"无法计算指纹");

    sutty::ssh::HostKeyInfo jump_key = key;
    jump_key.jump_index = 2;
    jump_key.jump_count = 3;
    const std::wstring jump_text = sutty::BuildHostKeyPromptText(jump_key);
    const bool jump_location = Contains(jump_text, L"jump 2/3");

    sutty::ssh::HostKeyInfo target_key = key;
    target_key.jump_index = 0;
    target_key.jump_count = 3;
    const std::wstring target_text = sutty::BuildHostKeyPromptText(target_key);
    const bool target_location = Contains(target_text, L"target via 3 jumps");

    sutty::ssh::HostKeyInfo legacy_jump_key = key;
    legacy_jump_key.jump_index = 1;
    legacy_jump_key.jump_count = 1;
    const std::wstring legacy_jump_text =
        sutty::BuildHostKeyPromptText(legacy_jump_key);
    const bool single_jump_unchanged =
        legacy_jump_text == text && !Contains(legacy_jump_text, L"jump ");

    const bool ok = content && default_cancel && empty_blob_fallback &&
                    jump_location && target_location && single_jump_unchanged;
    std::printf(
        "host_key_dialog content=%d default_cancel=%d empty_blob=%d "
        "jump_location=%d target_location=%d single_jump_unchanged=%d "
        "exit=%d\n",
        content ? 1 : 0, default_cancel ? 1 : 0, empty_blob_fallback ? 1 : 0,
        jump_location ? 1 : 0, target_location ? 1 : 0,
        single_jump_unchanged ? 1 : 0, ok ? 0 : 1);
    return ok ? 0 : 1;
}
