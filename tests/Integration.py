import json
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

format_tool, tidy, plugin, compiler = sys.argv[1:]


def run(argv, *, expected=0, **kwargs):
    result = subprocess.run(argv, capture_output=True, **kwargs)
    assert result.returncode == expected, (argv, result.returncode, result.stdout, result.stderr)
    return result


def wsl(*args, **kwargs):
    return run([format_tool, *map(str, args)], **kwargs)


def apply(source, edits):
    upper = len(source)
    for offset, length, text in reversed(edits):
        assert offset + length <= upper
        source = source[:offset] + text + source[offset + length:]
        upper = offset
    return source


def test_pipeline(root):
    path = root / "case.cpp"
    original = b"int f(int x){\n\nx ++ ;\nx *=  2;\nif(x) { x++;  }\nreturn x;\n}\n"
    path.write_bytes(original)
    flags = (path, "--", "-std=c++20")
    output = wsl("--verify-parse", *flags).stdout
    assert b"x++;\n\n  x *= 2;" in output and b"\n\n  return x;" in output
    assert wsl("--assume-filename", path, "--", "-std=c++20", input=output).stdout == output
    narrow_style = "--style={BasedOnStyle: LLVM, MaxEmptyLinesToKeep: 0}"
    compact = wsl(narrow_style, *flags).stdout
    assert compact == wsl(narrow_style, "--assume-filename", path, "--", "-std=c++20",
                          input=compact).stdout
    conventional = wsl("--mode=clang-format-only", *flags).stdout
    assert b"\n\n  return x;" not in conventional and conventional != output
    assert wsl("--dry-run", "--Werror", *flags, expected=1).stdout == b""
    assert wsl("--diff", *flags).stdout.startswith(b"--- ")
    report = json.loads(wsl("--output-replacements-json", *flags).stdout)
    edits = [(r["offset"], r["length"], r["text"].encode())
             for r in report["files"][0]["replacements"]]
    assert apply(original, edits) == output
    report = ET.fromstring(wsl("--output-replacements-xml", *flags).stdout)
    assert apply(original, [(int(r.attrib["offset"]), int(r.attrib["length"]),
                             (r.text or "").encode()) for r in report]) == output
    wsl("--offset=0", "--length=1", *flags, expected=5)
    wsl("--lines=300:301", *flags, expected=2)
    assert wsl("--mode=wsl-only", "--offset=0", "--length=1", *flags).stdout == original
    path.chmod(0o640)
    inode = path.stat().st_ino
    wsl("-i", *flags)
    assert path.read_bytes() == output and stat.S_IMODE(path.stat().st_mode) == 0o640
    assert path.stat().st_ino != inode
    inode = path.stat().st_ino
    wsl("-i", *flags)
    assert path.stat().st_ino == inode
    symlink = root / "link.cpp"
    symlink.symlink_to(path)
    wsl("-i", symlink, "--", "-std=c++20", expected=6)

    invalid = root / "invalid.cpp"
    invalid.write_bytes(b"int f() { {{{")
    before = path.read_bytes()
    wsl("-i", path, invalid, "--", "-std=c++20", expected=4)
    assert path.read_bytes() == before and invalid.read_bytes() == b"int f() { {{{"
    assert not list(root.glob("*.wsl-*"))


def test_context(root):
    ctx = root / "context"
    ctx.mkdir()
    source = ctx / "a.cpp"
    header = ctx / "a.h"
    source.write_text('#include "a.h"\nint go() { return f(VALUE); }\n')
    body = b"inline int f(int x) {\n\n    return x;\n}\n"
    header.write_bytes(body)
    wsl(source, expected=3)
    database = ctx / "compile_commands.json"
    commands = [{"directory": str(ctx), "file": "a.cpp",
                 "arguments": [compiler, "-DVALUE=42", "-std=c++20", "-c",
                               "-MMD", "-MF", "unused.d", "-o", "unused.o", "a.cpp"]}]
    database.write_text(json.dumps(commands))
    wsl("--mode=wsl-only", "-p", ctx, source)
    assert not (ctx / "unused.d").exists() and not (ctx / "unused.o").exists()
    wsl("--mode=wsl-only", "-p", ctx, header, expected=3)
    args = ("--mode=wsl-only", "-p", ctx, "--tu", source, header)
    assert b"{\n    return" in wsl(*args).stdout
    overlaid = body.replace(b"return x", b"return x + 17")
    result = wsl("--mode=wsl-only", "-p", ctx, "--tu", source,
                 "--assume-filename", header, input=overlaid).stdout
    assert b"return x + 17" in result and b"{\n    return" in result
    assert header.read_bytes() == body
    database.write_text(json.dumps(commands * 2))
    wsl(*args, expected=3)
    wsl("--compile-command=1", *args)
    other = ctx / "other.cpp"
    other.write_text('#include "a.h"\nint other(int x) { return f(x); }\n')
    second = {"directory": str(ctx), "file": "other.cpp",
              "arguments": [compiler, "-std=c++20", "-c", "other.cpp"]}
    database.write_text(json.dumps(commands + [second]))
    both = (*args, "--tu", other)
    assert wsl(*both).stdout == wsl(*args).stdout
    header.write_bytes(b"inline int f(int x) {\n\n    return x + WRAP;\n}\n")
    commands[0]["arguments"].insert(1, "-DWRAP=1")
    second["arguments"].insert(1, "-DWRAP=2")
    # Both configs protect the expansion statement, so these still agree.
    database.write_text(json.dumps(commands + [second]))
    wsl(*both)
    header.write_bytes(b"inline int f(int x) {\n\n    return x;\n}\n")
    second["arguments"].insert(1, "-Dx=param")
    database.write_text(json.dumps(commands + [second]))
    wsl(*both, expected=5)


def test_protection(root):
    path = root / "safety.cpp"
    body = (b"#define EXEC(X) ((X)++)\n"
            b"void f(int x) {\n\n"
            b"  EXEC(x);\n"
            b"\n  x++;\n"
            b"  // NOLINTNEXTLINE(wsl-style)\n\n"
            b"  x++;\n"
            b"  // wsl-off\n\n\n"
            b"  x++;\n"
            b"}\n")
    path.write_bytes(body)
    args = (path, "--", "-std=c++20")
    actual = wsl("--mode=wsl-only", *args).stdout
    assert actual == body
    path.write_bytes(b"void f(int x) {\n\n  ++x; // NOLINT(wsl-style)\n}\n")
    assert wsl("--mode=wsl-only", *args).stdout == path.read_bytes()
    path.write_bytes(b"#define LINE __LINE__\nvoid f(int x) {\n\n  x += LINE;\n}\n")
    assert wsl("--mode=wsl-only", *args).stdout == path.read_bytes()
    skipped = b"#if 0\n/* ignored */\n\nthis does not parse\n#endif\n"
    active = b"void f(int x) {\n\n    x++;\n}\n"
    path.write_bytes(skipped + active)
    assert wsl("--mode=wsl-only", *args).stdout == skipped + active.replace(b"\n\n", b"\n")
    path.write_bytes(b"void f(int x){\n // wsl-off\n x   ++;\n // wsl-on\n}\n")
    before = path.read_bytes()
    wsl("-i", *args, expected=5)
    assert path.read_bytes() == before
    result = wsl("--fallback-wsl-only", *args)
    assert b"using WSL-only" in result.stderr and result.stdout == before

    bad_config = root / "bad.yaml"
    bad_config.write_text("Rules: {If: impossible}\n")
    wsl("--wsl-config", bad_config, *args, expected=2)
    result = run([tidy, "--load=" + plugin, "--checks=-*,wsl-style", "--warnings-as-errors=*",
                  "--config={CheckOptions: {wsl-style.ConfigFile: bad.yaml}}", str(path),
                  "--", "-std=c++20"], expected=1)
    assert b"bad.yaml" in result.stderr or b"bad.yaml" in result.stdout

    header = root / "log.h"
    header.write_text("namespace std { struct source_location { static int current(); }; }\n"
                      "void log(int line = std::source_location::current());\n")
    default_arg = b'#include "log.h"\nvoid f() {\n\n    log();\n}\n'
    path.write_bytes(default_arg)
    assert wsl("--mode=wsl-only", *args).stdout == default_arg


def test_language_matrix(root):
    source = b"int f(int x) {\n\n    x++;\n    return x;\n\n}\n"
    for extension, standards in (("c", ("c11", "c17", "c23")),
                                  ("cpp", ("c++17", "c++20", "c++23"))):
        for standard in standards:
            path = root / ("language." + extension)
            opts = ("--verify-parse", "--assume-filename", path, "--", "-std=" + standard)
            for mode in ("full", "wsl-only"):
                actual = wsl("--mode=" + mode, *opts, input=source).stdout
                assert b"{\n\n" not in actual
                assert wsl("--mode=" + mode, *opts, input=actual).stdout == actual

    coroutine = b"""#include <coroutine>
struct task {
    struct promise_type {
        task get_return_object() { return {}; }
        std::suspend_never initial_suspend() { return {}; }
        std::suspend_never final_suspend() noexcept { return {}; }
        void return_void() {}
        void unhandled_exception() {}
    };
};
task run() {

    co_await std::suspend_never{};
    co_return;

}
"""
    args = ("--mode=wsl-only", "--verify-parse", "--assume-filename", root / "coro.cpp",
            "--", "-std=c++20")
    expected = coroutine.replace(b"task run() {\n\n", b"task run() {\n")
    expected = expected.replace(b"    co_return;\n\n}", b"    co_return;\n}")
    with ThreadPoolExecutor(max_workers=3) as pool:
        results = list(pool.map(lambda _: wsl(*args, input=coroutine).stdout, range(3)))
    assert all(result == expected for result in results)

    unicode = 'void f() {\r\n\r\n    const char *s = u8"Ж";\r\n\r\n}'.encode()
    options = ("--mode=wsl-only", "--assume-filename", root / "utf8.cpp", "--", "-std=c++17")
    actual = wsl(*options, input=unicode).stdout
    assert actual == unicode.replace(b"\r\n\r\n", b"\r\n")
    same_line = b"void a(); void b();\nvoid f() {\n    a(); b();\n}\n"
    assert wsl(*options, input=same_line).stdout == same_line


with tempfile.TemporaryDirectory(prefix="clang-wsl-integration-") as work:
    root = Path(work).resolve()
    test_pipeline(root)
    test_context(root)
    test_protection(root)
    test_language_matrix(root)
