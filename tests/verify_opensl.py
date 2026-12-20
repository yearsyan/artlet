#!/usr/bin/env python3
"""Exercise OpenSL ES on the silent clock and SDL dummy playback/recording devices."""

from verify_ndk_audio import run_probe

if __name__ == "__main__":
    run_probe(opensl=True)
