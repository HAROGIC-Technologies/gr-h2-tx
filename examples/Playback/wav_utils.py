import os
import struct


def get_iq_wav_sample_rate(wav_path, max_rate=62.5e6):
    """
    Read IQ WAV sample rate.

    If SampleRate in the WAV fmt chunk is 0, calculate it from:
        SampleRate = ByteRate / BlockAlign

    The HTRA TX maximum playback sample rate is 62.5 MS/s.
    """

    if not os.path.isfile(wav_path):
        return 62.5e6

    with open(wav_path, "rb") as f:
        # RIFF
        if f.read(4) != b"RIFF":
            raise ValueError("Invalid WAV file: RIFF header not found")

        # RIFF chunk size
        f.read(4)

        # WAVE
        if f.read(4) != b"WAVE":
            raise ValueError("Invalid WAV file: WAVE header not found")

        while True:
            chunk_id = f.read(4)

            if len(chunk_id) < 4:
                break

            chunk_size_data = f.read(4)

            if len(chunk_size_data) < 4:
                break

            chunk_size = struct.unpack("<I", chunk_size_data)[0]

            if chunk_id == b"fmt ":
                fmt_data = f.read(chunk_size)

                if len(fmt_data) < 16:
                    raise ValueError("Invalid WAV fmt chunk")

                (
                    audio_format,
                    channels,
                    sample_rate,
                    byte_rate,
                    block_align,
                    bits_per_sample,
                ) = struct.unpack_from("<HHIIHH", fmt_data, 0)

                if sample_rate > 0:
                    fs = float(sample_rate)

                elif block_align > 0 and byte_rate > 0:
                    fs = float(byte_rate) / float(block_align)

                else:
                    raise ValueError(
                        "Cannot determine WAV sample rate"
                    )

                if fs > max_rate:
                    raise ValueError(
                        "WAV sample rate %.3f MS/s exceeds "
                        "HTRA maximum %.3f MS/s"
                        % (fs / 1e6, max_rate / 1e6)
                    )

                return fs

            # Skip other chunks.
            # WAV chunks are padded to even byte boundaries.
            f.seek(chunk_size + (chunk_size & 1), 1)

    raise ValueError("WAV fmt chunk not found")
