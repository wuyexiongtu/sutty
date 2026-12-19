#include "sutty/version.h"

#include <cstdio>
#include <cstring>

#if !defined(_M_X64)
#error "sutty requires the x64 compiler target"
#endif

#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0601
#error "sutty requires _WIN32_WINNT=0x0601 (Windows 7)"
#endif

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {
        std::printf("%s %s\n", sutty::kProductName, sutty::version_string());
        return 0;
    }

    std::printf("%s %s\n", sutty::kProductName, sutty::version_string());
#if _WIN32_WINNT == 0x0601
    std::printf("target=x64 win7=yes\n");
#else
    std::printf("target=x64 win7=no\n");
#endif
    return 0;
}
