from pathlib import Path
import os
import subprocess
import sys
import tempfile

cmake, build, config, llvm, clang, tidy, compiler, formatter, plugin = sys.argv[1:]
tests = Path(__file__).resolve().parent
configuration = ["--config", config] if config else []


def run(*args):
    subprocess.run(args, check=True)


with tempfile.TemporaryDirectory(prefix="clang-wsl-package-") as directory:
    root = Path(directory).resolve()
    prefix = root / "install"
    consumer = root / "consumer"
    subprocess.run([cmake, "--install", build, "--prefix", "/install", *configuration],
                   env={**os.environ, "DESTDIR": str(root)}, check=True)
    run(cmake, "-S", tests / "package", "-B", consumer, f"-DCMAKE_PREFIX_PATH={prefix}",
        f"-DLLVM_DIR={llvm}", f"-DClang_DIR={clang}")
    run(cmake, "--build", consumer, *configuration)
    executable = consumer / "clang-wsl-package-check"
    if not executable.is_file():
        executable = consumer / config / executable.name
    run(executable)
    run(sys.executable, tests / "Integration.py", root / (Path("/install") / formatter).relative_to("/"),
        tidy, root / (Path("/install") / plugin).relative_to("/"), compiler)
