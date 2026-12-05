# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Linux credential gate. No host accounts, service commands or hardware access.

Run in a disposable root-capable Linux test environment with systemd-tmpfiles
and util-linux installed. All account files and runtime entries are private.
"""
import os
from pathlib import Path
import re
import select
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest


PKG = Path(__file__).resolve().parents[1]


@unittest.skipUnless(sys.platform.startswith("linux") and os.geteuid() == 0 and
                     all(shutil.which(c) for c in ("systemd-tmpfiles", "setpriv", "flock")),
                     "requires disposable Linux root with systemd-tmpfiles and util-linux")
class TestCameraLockPermissions(unittest.TestCase):
    def test_packaged_identities_and_first_boot_lock(self):
        units = {}
        for unit in ("pitrac-boardd", "pitrac-camd", "pitrac-lm", "pitrac-web-v4"):
            text = (PKG / "templates" / f"{unit}.service.template").read_text(encoding="utf-8")
            units[unit] = dict(re.findall(r"^(User|Group|SupplementaryGroups)=(.+)$", text, re.M))
        users = {u["User"] for u in units.values()}
        names = users | {name for u in units.values() for name in u["SupplementaryGroups"].split()}
        ids = {name: 61000 + i for i, name in enumerate(sorted(names))}

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            rules = root / "etc/tmpfiles.d"
            rules.mkdir(parents=True)
            run = root / "run"
            run.mkdir()
            run.chmod(0o755)
            (root / "etc/passwd").write_text("root:x:0:0::/:/bin/false\n" + "".join(
                f"{u}:x:{ids[u]}:{ids[u]}::/:/bin/false\n" for u in users))
            (root / "etc/group").write_text("root:x:0:\n" + "".join(f"{g}:x:{i}:\n" for g, i in ids.items()))
            shutil.copyfile(PKG / "tmpfiles/pitrac-v4.conf", rules / "pitrac-v4.conf")
            create = ["systemd-tmpfiles", "--create", f"--root={root}", "--prefix=/run/pitrac-camera"]
            subprocess.run(create, check=True, timeout=10, umask=0o077)
            lock = run / "pitrac-camera/camera.lock"
            for path, mode in ((lock.parent, 0o2750), (lock, 0o640)):
                st = path.stat()
                self.assertEqual((stat.S_IMODE(st.st_mode), st.st_uid, st.st_gid),
                                 (mode, ids["pitrac-cam"], ids["pitrac-cam-lock"]))

            # An upgrade may find a pre-F1 lock; fix metadata in place,
            # never truncate it or split ownership across two inodes.
            lock.write_bytes(b"old sentinel")
            original = lock.stat().st_ino
            os.chown(lock, ids["pitrac-cam"], ids["pitrac-cam"])
            lock.chmod(0o600)
            subprocess.run(create, check=True, timeout=10)
            st = lock.stat()
            self.assertEqual((st.st_ino, st.st_gid, stat.S_IMODE(st.st_mode), lock.read_bytes()),
                             (original, ids["pitrac-cam-lock"], 0o640, b"old sentinel"))

            def cmd(unit, script):
                u = units[unit]
                groups = ",".join(str(ids[g]) for g in u["SupplementaryGroups"].split())
                return ["setpriv", f"--reuid={ids[u['User']]}", f"--regid={ids[u['Group']]}",
                        "--groups=" + groups, "--no-new-privs", "/bin/sh", "-ec", script]

            # setpriv inherits run as cwd before dropping credentials; the
            # private temp root need not be made traversable to any other user.
            probe = cmd("pitrac-boardd", "test ! -w pitrac-camera; test ! -w pitrac-camera/camera.lock; "
                        "exec 9<pitrac-camera/camera.lock; flock -xn 9")
            subprocess.run(cmd("pitrac-web-v4", "test ! -x pitrac-camera"), cwd=run, check=True, timeout=5)
            for unit in ("pitrac-camd", "pitrac-lm"):
                holder = cmd(unit, "exec 9<>pitrac-camera/camera.lock; flock -xn 9; echo held; read -r release")
                with subprocess.Popen(holder, cwd=run, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as camera:
                    try:
                        self.assertTrue(select.select([camera.stdout], [], [], 5)[0], "camera lock timeout")
                        self.assertEqual(camera.stdout.readline(), b"held\n")
                        inode = lock.stat().st_ino
                        subprocess.run(create, check=True, timeout=10)
                        self.assertEqual(lock.stat().st_ino, inode, "upgrade replaced in-use lock")
                        blocked = subprocess.run(probe, cwd=run, timeout=5)
                        self.assertEqual(blocked.returncode, 1, "boardd must see the camera's flock")
                    finally:
                        camera.communicate(input=b"exit\n", timeout=5)
                subprocess.run(probe, cwd=run, check=True, timeout=5)
            lock.chmod(0o600)
            self.assertNotEqual(subprocess.run(probe, cwd=run, timeout=5).returncode, 0)
