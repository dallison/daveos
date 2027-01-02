"""Exercise persistent account upgrades on small, disposable ext4 images."""

import unittest

from mkext4 import Ext4Image, install_path


class DriverAccountsTest(unittest.TestCase):
    def setUp(self):
        self.local = Ext4Image(32768)
        self.shipped = Ext4Image(32768)
        self.rows = {
            "etc/passwd": (b"local:x:1001:1001:Local:/home/local:/bin/sh",
                           b"drv-net:x:202:202:DaveOS driver:/nonexistent:/bin/false"),
            "etc/group": (b"local:x:1001:", b"drv-net:x:202:"),
            "etc/shadow": (b"local:!:19755:0:99999:7:::", b"drv-net:*:19755:0:99999:7:::"),
        }
        for path, (local, driver) in self.rows.items():
            install_path(self.local, path, local, 0o600)
            install_path(self.shipped, path, b"other:ignored\n" + driver + b"\n")

    def test_preserve_local_and_append_once(self):
        self.local.merge_driver_accounts(self.shipped)
        self.local.merge_driver_accounts(self.shipped)
        for path, ino, _ in self.local.walk():
            if path in self.rows:
                data, mode = self.local.read_file(ino)
                self.assertEqual(data, b"\n".join(self.rows[path]) + b"\n")
                self.assertEqual(mode & 0o777, 0o600)

    def test_reject_local_id_collision(self):
        install_path(self.local, "etc/passwd", b"local:x:202:1001:Local:/home/local:/bin/sh\n")
        with self.assertRaisesRegex(ValueError, "drv-net"):
            self.local.merge_driver_accounts(self.shipped)

    def test_reject_existing_login(self):
        install_path(self.local, "etc/shadow", b"drv-net::19755:0:99999:7:::\n")
        with self.assertRaisesRegex(ValueError, "drv-net"):
            self.local.merge_driver_accounts(self.shipped)


if __name__ == "__main__":
    unittest.main()
