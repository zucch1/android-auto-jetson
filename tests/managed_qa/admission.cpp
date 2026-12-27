// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../tools/managed-qa/Admission.hpp"

#include <cstdlib>

// admission ETC LEASE_FD: exit 0 admitted, 2 refused. Only this driver accepts
// another etc directory and owner; the bench binaries always use root's /etc.
int main(int argc, char** argv) {
    if (argc != 3) return 3;
    aa::config::mode::File etc{::open(argv[1], O_RDONLY | O_DIRECTORY | O_NOFOLLOW)};
    return aa::qa::admitted(etc.fd, ::getuid(), std::atoi(argv[2])) ? 0 : 2;
}
