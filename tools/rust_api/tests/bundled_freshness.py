"""Run from tools/rust_api or a consuming Cargo workspace (-p <consumer>)."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

if any(key in os.environ for key in ("LBUG_CMAKE_BUILD_DIR", "LBUG_LIBRARY_DIR", "DOCS_RS")):
    sys.exit("Run with bundled CMake, without prebuilt libraries or docs mode")

# Use the caller's profile so a consumer can reproduce a Clippy cache miss
# without compiling a second test profile.
args = sys.argv[1:]
if "--clippy" in args:
    args.remove("--clippy")
    command = ["cargo", "clippy", "--locked", "--all-targets", *args]
else:
    command = ["cargo", "test", "--locked", "--lib", "--no-run", *args]


def expect_fresh(reason):
    output = subprocess.check_output([*command, "--message-format=json"], text=True)
    libraries = [
        msg for msg in map(json.loads, output.splitlines())
        if msg["reason"] == "compiler-artifact" and msg["target"]["name"] == "lbug"
    ]
    if not libraries or not all(lib["fresh"] for lib in libraries):
        sys.exit(f"Expected a cached lbug library {reason}")
    return Path(libraries[0]["manifest_path"]).parent


subprocess.run(command, check=True)
crate = expect_fresh("on the unchanged second build")
# Even with a warm CMake tree, a new generated file must not dirty the crate.
# Use an isolated file so the probe never replaces a linked archive.
root = crate / "lbug-src"
if not root.is_dir():  # In-source Windows checkout without symlink support.
    root = crate.parents[1]
with tempfile.NamedTemporaryFile(dir=root / "extension/fts/build"):
    expect_fresh("after writing an FTS build output")
print("Unchanged bundled lbug library reused")
