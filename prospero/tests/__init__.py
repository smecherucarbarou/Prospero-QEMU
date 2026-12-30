# SPDX-License-Identifier: MIT
import time


def remove_tempdir(temporary, limit=15):
    """temporary.cleanup(), waiting while Windows still holds files of a process that has just ended."""
    deadline = time.monotonic() + limit
    while True:
        try:
            return temporary.cleanup()
        except PermissionError:
            if time.monotonic() > deadline:
                raise
            time.sleep(0.2)
