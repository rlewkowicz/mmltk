# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at http://mozilla.org/MPL/2.0/.
import subprocess


def generate(output, protocol, mode):
    if mode == "private-code":
        # Core interfaces come from libmozwayland, not this hidden protocol unit.
        output.write(
            '#pragma GCC visibility push(default)\n'
            '#include "wayland-client-protocol.h"\n'
            '#pragma GCC visibility pop\n\n'
        )
    with open(protocol) as source:
        output.write(subprocess.check_output(["wayland-scanner", mode], stdin=source, text=True))
