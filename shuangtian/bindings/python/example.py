"""霜天示例（Python）—— 一个入口，两种模式。

    python example.py              headless：离屏渲染 → 存 PNG（不弹窗）
    python example.py --window     真窗口：弹出来，可点击交互

两种模式的实现分别在 example_demo.py / example_window.py，本文件只做转发。
为什么要保留两个文件而不合并：它们的主循环形态根本不同——
headless 是「画几帧就截图退出」，真窗口是「跑到用户关窗」，
硬合在一起会让两个场景各自的代码路径都多一层 if。
"""
import os
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))

if "--window" in sys.argv:
    forwarded = [a for a in sys.argv[1:] if a != "--window"]
    sys.exit(subprocess.call([sys.executable, os.path.join(here, "example_window.py")] + forwarded))

forwarded = [a for a in sys.argv[1:] if a != "--window"]
sys.exit(subprocess.call([sys.executable, os.path.join(here, "example_demo.py")] + forwarded))
