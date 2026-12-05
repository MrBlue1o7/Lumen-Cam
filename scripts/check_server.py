#!/usr/bin/env python3
"""Runtime checks for M0; does not replace real Vulkan testing."""

import asyncio
import importlib.util
import os
import sys
import tempfile
from pathlib import Path

os.environ["ENHANCE_TOKEN"] = "test-token"
os.environ["ENHANCE_WORK_DIR"] = tempfile.mkdtemp(prefix="enhance-test-")
spec = importlib.util.spec_from_file_location("enhance_app", Path(__file__).parents[1] / "server/app.py")
app_module = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = app_module
spec.loader.exec_module(app_module)

from PIL import Image

assert app_module._parse_range("bytes=0-31", 100) == (0, 31)
assert app_module._parse_range("bytes=-32", 100) == (68, 99)
for invalid in ("bytes=100-100", "bytes=0", "items=0-1", "bytes=0-1,3-4"):
    try:
        app_module._parse_range(invalid, 100)
        raise AssertionError(f"Accepted invalid Range: {invalid}")
    except ValueError:
        pass
print("Range parsing checks passed")


async def check_cancellation():
    class FakeProcess:
        returncode = None
        killed = False

        async def communicate(self):
            await asyncio.sleep(60)

        def kill(self):
            self.killed = True
            self.returncode = -9

    fake = FakeProcess()
    work_dir = Path(tempfile.mkdtemp(prefix="enhance-cancel-"))
    Image.new("RGB", (2, 2)).save(work_dir / "input.jpg", "JPEG")
    job = app_module.Job("test", "hash", "local-ncnn", 4, work_dir, output_path=work_dir / "result.jpg")

    async def fake_subprocess(*args, **kwargs):
        return fake

    original = app_module.asyncio.create_subprocess_exec
    app_module.asyncio.create_subprocess_exec = fake_subprocess
    try:
        task = asyncio.create_task(app_module._run_ncnn(job))
        while job.process is None:
            await asyncio.sleep(0)
        task.cancel()
        try:
            await task
        except asyncio.CancelledError:
            pass
        assert task.cancelled()
        assert fake.killed, "ncnn child was left running after cancellation"
    finally:
        app_module.asyncio.create_subprocess_exec = original
    print("Cancelled inference kills its child process: passed")


asyncio.run(check_cancellation())
