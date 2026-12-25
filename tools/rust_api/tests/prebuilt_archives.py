"""Exercise the actual Cargo build script with a partial prebuilt tree."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory).resolve()
    crate = Path(__file__).resolve().parents[1]
    for name in ("Cargo.toml", "Cargo.lock", "build.rs"):
        shutil.copyfile(crate / name, root / name)
    (root / "src").mkdir()
    (root / "src/lib.rs").touch()
    source = root / "lbug-src"
    tree = root / "cmake"
    tree.mkdir()
    (tree / "CMakeCache.txt").write_text(
        f"CMAKE_HOME_DIRECTORY:INTERNAL={source}\nCMAKE_BUILD_TYPE:STRING=Debug\n"
    )
    archives = {}
    for name in ("fts", "algo", "json", "vector"):
        path = source / "extension" / name / "build" / f"lib{name}_static.lbug_extension"
        path.parent.mkdir(parents=True)
        archives[name] = path
    archives["fts"].write_bytes(b"fixture")
    env = os.environ.copy()
    for key in ("LBUG_LIBRARY_DIR", "LBUG_INCLUDE_DIR", "DOCS_RS"):
        env.pop(key, None)
    target = root / "target"
    env.update(
        LBUG_CMAKE_BUILD_DIR=str(tree),
        CARGO_TARGET_DIR=str(target),
        CARGO_PROFILE_DEV_OPT_LEVEL="0",
        CARGO_PROFILE_DEV_DEBUG="2",
    )

    def check_failure(expected):
        run = subprocess.run(
            ["cargo", "check", "--locked"], cwd=root, env=env,
            capture_output=True, text=True, check=False,
        )
        if not run.returncode or expected not in run.stderr:
            raise RuntimeError(run.stderr)
        return run.stderr.split(expected, 1)[1]

    diagnostic = check_failure("builtin extension")
    for name in ("algo", "json", "vector"):
        if str(archives[name].relative_to(source)) not in diagnostic:
            raise AssertionError(f"Missing diagnostic for {name}: {diagnostic}")
    if archives["fts"].name in diagnostic or list(target.rglob("liblbug_fts_static_extension.a")):
        raise AssertionError("Available FTS archive was reported missing or partially staged")

    # With every input present, staging should finish before the next
    # deliberately absent native dependency stops the synthetic build.
    for name, path in archives.items():
        path.write_bytes(name.encode())
    check_failure("Could not find")
    for name in archives:
        staged, = target.rglob(f"liblbug_{name}_static_extension.a")
        if staged.read_bytes() != name.encode():
            raise AssertionError(f"Wrong staged contents for {name}")
