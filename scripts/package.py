#!/usr/bin/env python3
"""Packs a .fb2k-component: the Windows DLL as x64/<name>.dll and/or a macOS bundle as mac/<name>.component/...

  package.py out.fb2k-component --mac build-mac/foo_ultimate_playcount.component
  package.py out.fb2k-component --dll build/x64/Release/foo_ultimate_playcount.dll --mac <bundle>   (both platforms)

Entries are written by hand (not shutil.make_archive) to keep forward slashes and the executable bit.
"""
import argparse
import os
import sys
import zipfile


def add_file(archive, path, arcname):
    info = zipfile.ZipInfo.from_file(path, arcname)
    info.compress_type = zipfile.ZIP_DEFLATED
    with open(path, "rb") as f:
        archive.writestr(info, f.read())


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("output")
    parser.add_argument("--dll", help="Windows x64 DLL")
    parser.add_argument("--mac", help="macOS .component bundle")
    args = parser.parse_args()
    if not args.dll and not args.mac:
        parser.error("give --dll and/or --mac")

    if os.path.exists(args.output):
        os.remove(args.output)
    with zipfile.ZipFile(args.output, "w") as archive:
        if args.dll:
            add_file(archive, args.dll, "x64/" + os.path.basename(args.dll))
        if args.mac:
            bundle = os.path.normpath(args.mac)
            if not os.path.isdir(bundle):
                sys.exit("not a bundle folder: " + bundle)
            base = os.path.dirname(bundle)
            for folder, _, files in os.walk(bundle):
                for name in sorted(files):
                    path = os.path.join(folder, name)
                    add_file(archive, path, "mac/" + os.path.relpath(path, base).replace(os.sep, "/"))
    print("Packaged", args.output)


if __name__ == "__main__":
    main()
