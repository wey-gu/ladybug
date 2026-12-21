"""Run from tools/rust_api or a consuming Cargo workspace (-p <consumer>)."""

import json
import os
import subprocess
import sys

if any(key in os.environ for key in ("LBUG_CMAKE_BUILD_DIR", "LBUG_LIBRARY_DIR", "DOCS_RS")):
    sys.exit("Run with bundled CMake, without prebuilt libraries or docs mode")

# Use a real Cargo invocation: the generated tree is timestamped while the
# build script runs, so inspecting its directives alone misses this regression.
command = ["cargo", "test", "--locked", "--lib", "--no-run", *sys.argv[1:]]
subprocess.run(command, check=True)
output = subprocess.check_output([*command, "--message-format=json"], text=True)
libraries = [
    msg for msg in map(json.loads, output.splitlines())
    if msg["reason"] == "compiler-artifact" and msg["target"]["name"] == "lbug"
]
if not libraries or not all(lib["fresh"] for lib in libraries):
    sys.exit("Expected a cached lbug library on the unchanged second build")
print("Unchanged bundled lbug library reused")
