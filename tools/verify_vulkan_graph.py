#!/usr/bin/env python3
"""Build and run CPU-only synthetic Vulkan renderpass-planner tests; no GPU/game."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[1]
def main():
    available=sorted(os.sched_getaffinity(0))
    os.sched_setaffinity(0,set(available[:1]))
    os.nice(15)
    with tempfile.TemporaryDirectory(prefix='mgr-vulkan-pass-') as directory:
        output=Path(directory)/'render-graph-test'
        subprocess.run(['clang++','-std=c++20','-O1','-Wall','-Wextra','-Werror',
                        '-I'+str(ROOT/'runtime/vulkan'),str(ROOT/'runtime/vulkan/render_graph.cpp'),
                        str(ROOT/'runtime/vulkan/render_graph_test.cpp'),'-o',str(output)],check=True)
        subprocess.run([str(output)],check=True)
if __name__=='__main__':main()
