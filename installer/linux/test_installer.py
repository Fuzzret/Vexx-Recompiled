"""Checks of the Linux installer and updater that need no game files.

    python3 -m unittest discover -s installer/linux -v
"""
import hashlib
import io
import os
import tempfile
import unittest
from unittest import mock

import setup
import updater


class Versions(unittest.TestCase):
    def test_order(self):
        tags = ["v0.1.0-beta.8", "v0.1.0-beta.9", "v0.1.0-beta.10", "v0.1.0", "v0.1.1-beta.1"]
        self.assertEqual(sorted(reversed(tags), key=updater.order), tags)

    def test_other_tags_are_ignored(self):
        for tag in (None, "", "nightly", "0.1.0", "v0.1", "v0.1.0-beta"):
            self.assertIsNone(updater.order(tag), tag)


class Download(unittest.TestCase):
    DATA = b"an installer" * 1000

    def fetch(self, digest):
        asset = {"digest": digest, "size": len(self.DATA), "browser_download_url": "x"}
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "file")
            with mock.patch.object(updater, "request", lambda url, timeout: io.BytesIO(self.DATA)), \
                    mock.patch("sys.stdout", io.StringIO()):
                try:
                    updater.download(asset, path, mock.Mock())
                except RuntimeError:
                    self.assertEqual(os.listdir(folder), [])    # nothing left behind
                    raise
            with open(path, "rb") as fh:
                return fh.read()

    def test_good(self):
        self.assertEqual(self.fetch("sha256:" + hashlib.sha256(self.DATA).hexdigest()), self.DATA)

    def test_wrong_hash(self):
        with self.assertRaises(RuntimeError):
            self.fetch("sha256:" + "0" * 64)

    def test_no_hash(self):
        with self.assertRaises(RuntimeError):
            self.fetch("")


class Paths(unittest.TestCase):
    def test_dragged_into_a_terminal(self):
        name = "/games/Vexx (USA).iso"
        for typed in (name, "'%s'" % name, '"%s"' % name, "/games/Vexx\\ \\(USA\\).iso", "  %s  " % name):
            self.assertEqual(setup.typed_path(typed), name, typed)

    def test_lone_apostrophe(self):
        self.assertEqual(setup.typed_path("/games/Bob's Vexx.iso"), "/games/Bob's Vexx.iso")

    def test_menu_entry_quoting(self):
        self.assertEqual(setup.exec_quote("/a b/vexx.sh"), '"/a b/vexx.sh"')
        self.assertEqual(setup.exec_quote("/100%/vexx.sh"), '"/100%%/vexx.sh"')
        self.assertEqual(setup.exec_quote("/a$b/vexx.sh"), '"/a\\\\$b/vexx.sh"')


if __name__ == "__main__":
    unittest.main()
