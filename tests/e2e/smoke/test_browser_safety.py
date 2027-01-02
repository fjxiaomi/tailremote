"""模拟浏览器启动参数和 Windows 环境，所有路径都禁止创建真实子进程。"""
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from . import web_harness as harness


class BrowserSafetyTest(unittest.TestCase):
    def setUp(self):
        # 不继承开发者终端可能设置的确认标记，也不能意外运行机器上已安装的浏览器。
        env = patch.dict(os.environ, {"CHROME": "example.exe"})
        env.start()
        self.addCleanup(env.stop)
        os.environ.pop("TAILREMOTE_ISOLATED_BROWSER_TESTS", None)
        system = patch.object(harness.platform, "system", return_value="Windows")
        self.system = system.start()
        self.addCleanup(system.stop)
        launch = patch.object(harness.subprocess, "Popen", side_effect=AssertionError("禁止实际启动"))
        self.launch = launch.start()
        self.addCleanup(launch.stop)

    def test_windows_blocks_discovery_and_direct_launch(self):
        with tempfile.TemporaryDirectory() as tmp:
            profile = Path(tmp)
            for explicit in (None, "example.exe"):
                with self.assertRaisesRegex(SystemExit, "已停止浏览器测试"):
                    harness.find_chrome(explicit)
            for headed in (False, True):
                with self.assertRaisesRegex(SystemExit, "已停止浏览器测试"):
                    harness.launch_chrome("example.exe", profile, headed=headed)
            self.launch.assert_not_called()
            self.assertEqual(list(profile.iterdir()), [])

    def test_isolated_windows_merges_switches(self):
        os.environ["TAILREMOTE_ISOLATED_BROWSER_TESTS"] = "1"
        extra = ["--disable-features=Other,AutofillAmbientAutofill", "--lang=zh-CN", "--disable-features=More"]
        # 模拟调试端口就绪，验证最终送往进程的参数，而不只检查辅助函数的返回值。
        with tempfile.TemporaryDirectory() as tmp:
            profile = Path(tmp)
            (profile / "DevToolsActivePort").write_bytes(b"1234\r\n/devtools/browser/test\r\n")
            self.launch.side_effect = None
            self.launch.return_value.poll.return_value = None
            harness.launch_chrome("example.exe", profile, extra_flags=extra)
            argv = self.launch.call_args.args[0]
            self.assertEqual([f for f in argv if f.startswith("--disable-features=")], [
                "--disable-features=AutofillAiWalletPrivatePasses,AutofillAmbientAutofill,Other,More"
            ])
            self.assertIn("--lang=zh-CN", argv)

    def test_other_platforms_keep_existing_flags(self):
        for name in ("Darwin", "Linux"):
            self.system.return_value = name
            harness._check_browser_test_environment()
            flags = ["--disable-features=Other", "--lang=zh-CN"]
            self.assertEqual(harness._browser_extra_flags(flags), flags)
