# -*- Python -*-
import os

import lit.formats
from lit.llvm import llvm_config

config.name = "KRAFTWERK"
config.test_format = lit.formats.ShTest()
config.suffixes = [".mlir", ".test"]
config.test_source_root = os.path.dirname(__file__)
config.test_exec_root = os.path.join(config.kraftwerk_obj_root, "test")
config.excludes = ["Inputs", "CMakeLists.txt", "lit.cfg.py", "lit.site.cfg.py"]

llvm_config.with_system_environment(["HOME", "TMP", "TEMP"])
llvm_config.use_default_substitutions()

tool_dirs = [os.path.join(config.kraftwerk_obj_root, "bin"), config.llvm_tools_dir]
llvm_config.with_environment("PATH", config.llvm_tools_dir, append_path=True)
llvm_config.add_tool_substitutions(["kraftwerk-opt", "kraftwerk-flagcheck", "kraftwerk-lift", "kraftwerk-difftest", "kraftwerk-server"], tool_dirs)

if getattr(config, "kraftwerk_have_simba", False):
    config.available_features.add("simba")

# The difftest runs VEX code on this CPU (Unicorn cannot execute it).
def host_cpu_flags():
    try:
        with open("/proc/cpuinfo") as f:
            for line in f:
                if line.startswith("flags"):
                    return set(line.split(":", 1)[1].split())
    except OSError:
        pass
    return set()

if {"avx2", "fma"} <= host_cpu_flags():
    config.available_features.add("host-avx2")
