#include <libssh2.h>
#include <openssl/crypto.h>
#include <vterm.h>
#include <zlib.h>

#include <cstdio>

int main() {
    VTerm* vt = vterm_new(24, 80);
    if (vt == nullptr) {
        std::printf("libvterm=create-failed\n");
        return 1;
    }
    vterm_free(vt);

    std::printf("libssh2=%s\n", libssh2_version(0));
    std::printf("openssl=%s\n", OpenSSL_version(OPENSSL_VERSION));
    std::printf("zlib=%s\n", zlibVersion());
    std::printf("libvterm=link-ok\n");
    return 0;
}
