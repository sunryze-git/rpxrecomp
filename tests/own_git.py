"""Import this in a test that makes scratch Git repositories.

A Git hook or `git rebase --exec` sets GIT_DIR and more to this repository. They win over `git -C` and the
current folder, so the test would change this repository and not its own.
"""

import os

for name in [name for name in os.environ if name.startswith("GIT_")]:
    del os.environ[name]
