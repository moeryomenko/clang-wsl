import os
import shlex
import lit.formats

config.name = "clang-wsl"
config.test_format = lit.formats.ShTest(execute_external=False)
config.suffixes = [".test"]
config.test_source_root = os.path.dirname(__file__)
config.test_exec_root = os.path.join(lit_config.params["build"], "lit")
for name in ["formatter", "tidy", "plugin", "filecheck"]:
    config.substitutions.append(("%" + name, shlex.quote(lit_config.params[name])))
for name in ["LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH"]:
    if name in os.environ:
        config.environment[name] = os.environ[name]
