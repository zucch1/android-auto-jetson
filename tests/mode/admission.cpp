// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/config/InstallationMode.hpp>

// This process never enters an operational backend. Only the test driver
// accepts a different etc directory and owner.
int main(int argc, char** argv) {
    using namespace aa::config::mode;
    if (argc < 2) return 3;
    File etc{::open(argv[1], O_RDONLY | O_DIRECTORY | O_NOFOLLOW)};
    int lease = -1;
    switch (admit(etc.fd, ::getuid(), argc == 3, lease)) {
    case Admission::standalone: return 0;
    case Admission::test: return 1;
    case Admission::refuse: return 2;
    }
    return 3;
}
