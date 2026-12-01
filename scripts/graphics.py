"""Build and verify guest-produced pixels; --display sdl opens the real QEMU window."""
import argparse
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.graphics import GraphicsMode,run_graphics
parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument("--display",choices=("none","sdl"),default="none")
parser.add_argument("--qemu")
parser.add_argument("--width",type=int,default=640);parser.add_argument("--height",type=int,default=480)
parser.add_argument("--padding",type=int,default=16);parser.add_argument("--hold-seconds",type=int,default=0)
parser.add_argument("--without-device",action="store_true");parser.add_argument("--without-vulkan",action="store_true")
args=parser.parse_args()
mode=GraphicsMode(args.width,args.height,args.width+args.padding)
report,_=run_graphics(mode,args.display,args.qemu,not args.without_device,args.hold_seconds,not args.without_vulkan)
sys.exit(0 if report["passed"] else 1)
