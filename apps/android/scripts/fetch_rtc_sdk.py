#!/usr/bin/env python3
"""Fetch the Volcengine RTC Android SDK into the module that consumes it.

The SDK is not committed: this downloads the official archive once (or reuses
a cached copy), then places the AAR where Gradle resolves it and the arm64
shared libraries where the APK packs them.
"""
import argparse
import os
from pathlib import Path
import shutil
import sys
import urllib.request
import zipfile

ANDROID = Path(__file__).resolve().parents[1]
APP = ANDROID / "app"
CACHE = ANDROID / ".rtc-sdk"
ARCHIVE = "volcengine-rtc-android-3.60.108.100.zip"
OFFICIAL_URL = (
    "https://portal.volccdn.com/obj/volcfe/cloud-universal-doc/"
    "upload_b1184f509060a500915e0fb14599d9e2.zip"
)
MIRROR_BASE = os.environ.get("CROSSDESK_RTC_SDK_BASE_URL", "http://47.87.64.220/sdk")
ABI = "arm64-v8a"


def download(destination: Path) -> None:
    sources = [OFFICIAL_URL, f"{MIRROR_BASE.rstrip('/')}/{ARCHIVE}"]
    for source in sources:
        try:
            print(f"Fetching Volcengine RTC Android SDK from {source}")
            with urllib.request.urlopen(source, timeout=120) as response, \
                    open(destination, "wb") as target:
                shutil.copyfileobj(response, target)
            if destination.stat().st_size > 1024 * 1024:
                return
        except Exception as error:  # noqa: BLE001 - any source may be unavailable
            print(f"  {error}", file=sys.stderr)
        destination.unlink(missing_ok=True)
    raise SystemExit("Unable to download the Volcengine RTC Android SDK")


def install(archive: Path, libs: Path, jni: Path) -> None:
    with zipfile.ZipFile(archive) as bundle:
        names = bundle.namelist()
        aar = next((name for name in names if name.endswith("VolcEngineRTC-lite.aar")), None)
        if aar is None:
            raise SystemExit("VolcEngineRTC-lite.aar is missing from the SDK archive")
        libs.mkdir(parents=True, exist_ok=True)
        with bundle.open(aar) as source, open(libs / "VolcEngineRTC-lite.aar", "wb") as target:
            shutil.copyfileobj(source, target)
        jni.mkdir(parents=True, exist_ok=True)
        copied = 0
        for name in names:
            if name.startswith(f"{ABI}/") and name.endswith(".so"):
                with bundle.open(name) as source, open(jni / Path(name).name, "wb") as target:
                    shutil.copyfileobj(source, target)
                copied += 1
        if copied == 0:
            raise SystemExit(f"No {ABI} shared libraries in the SDK archive")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--force", action="store_true", help="Reinstall even when present")
    args = parser.parse_args()

    libs = APP / "libs"
    jni = APP / "build" / "rtcsdk" / ABI
    aar = libs / "VolcEngineRTC-lite.aar"
    if not args.force and aar.is_file() and any(jni.glob("libvolcenginertc.so")):
        print("Volcengine RTC Android SDK already installed")
        return

    CACHE.mkdir(parents=True, exist_ok=True)
    archive = CACHE / ARCHIVE
    if args.force or not archive.is_file():
        download(archive)
    install(archive, libs, jni)
    print(f"Installed {aar} and the {ABI} runtime into {jni}")


if __name__ == "__main__":
    main()
