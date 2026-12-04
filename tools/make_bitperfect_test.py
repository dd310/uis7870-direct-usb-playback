"""Write the bit-perfect test files for the diagnostic build and print the CRC each one must give.

Each file is stereo PCM: one second of silence, BLOCK_FRAMES frames of seeded pseudo-random noise (peak
about -30 dBFS; none of the three seeds gives an all-zero first frame), one second of silence. The
diagnostic shim (build_usb_shim.py --diag) opens its CRC window at the first frame with a non-zero sample
after at least half a second of all-zero frames, and logs the CRC-32 of the BLOCK_FRAMES frames the
playing stream hands to the DAC as S32_LE (a 16-bit sample is sample << 16, a 24-bit sample is sample <<
8; a float stream made from a 24-bit file converts exactly). Where playback starts in the leading silence
does not matter. A player or system path that resamples, changes the gain, dithers or applies an effect
gives another CRC.

Standard library only. Usage: python tools/make_bitperfect_test.py [output folder]
"""
import os
import struct
import sys
import wave
import zlib

BLOCK_FRAMES = 131072  # DIAG_CRC_WINDOW_FRAMES in usb_hal_shim.c
# (bits, rate, seed); tools/desk_test_shim.c makes the same blocks and checks the same CRCs
FILES = (
    (16, 44100, 0x9E3779B9),
    (24, 96000, 0x7F4A7C15),
    (24, 44100, 0x2545F491),
)


def noise_block(bits, seed):
    """Interleaved stereo samples: xorshift32, one step per sample, the top bits kept, 5 bits quieter"""
    x = seed
    shift = 32 - bits + 5
    out = []
    for _ in range(BLOCK_FRAMES * 2):
        x ^= (x << 13) & 0xFFFFFFFF
        x ^= x >> 17
        x ^= (x << 5) & 0xFFFFFFFF
        signed = x - (1 << 32) if x & 0x80000000 else x
        out.append(signed >> shift)
    return out


def main():
    out_dir = sys.argv[1] if len(sys.argv) > 1 else "."
    os.makedirs(out_dir, exist_ok=True)
    for bits, rate, seed in FILES:
        block = noise_block(bits, seed)
        s32 = struct.pack(f"<{len(block)}i", *(v << (32 - bits) for v in block))
        crc = zlib.crc32(s32)
        width = bits // 8
        if bits == 16:
            pcm = struct.pack(f"<{len(block)}h", *block)
        else:
            pcm = b"".join((v & 0xFFFFFF).to_bytes(3, "little") for v in block)
        silence = bytes(rate * 2 * width)
        path = os.path.join(out_dir, f"bitperfect_{bits}bit_{rate}.wav")
        with wave.open(path, "wb") as wf:
            wf.setnchannels(2)
            wf.setsampwidth(width)
            wf.setframerate(rate)
            wf.writeframes(silence + pcm + silence)
        print(f"{path}: {bits}-bit {rate} Hz, expect crc={crc:08x} frames={BLOCK_FRAMES} rate={rate}")


if __name__ == "__main__":
    main()
