#!/usr/bin/python3 -I
"""Chunked AES-GCM encryption for QEMU migration state streams."""
import argparse
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
import os
from pathlib import Path
import secrets
import struct
import sys


MAGIC = b"T9VMST2\0"
CHUNK_SIZE = 1024 * 1024
MAX_RECORD = CHUNK_SIZE + 16


def load_key(path):
    encoded = Path(path).read_bytes()
    if len(encoded) != 64 or any(c not in b"0123456789abcdef" for c in encoded):
        raise RuntimeError("VM state key has an invalid format")
    return bytes.fromhex(encoded.decode("ascii"))


def read_exact(stream, count):
    chunks = bytearray()
    while len(chunks) < count:
        part = stream.read(count - len(chunks))
        if not part:
            raise RuntimeError("encrypted VM state is truncated")
        chunks.extend(part)
    return bytes(chunks)


def encrypt_stream(output_path, key):
    salt = secrets.token_bytes(8)
    temporary = f"{output_path}.tmp-{os.getpid()}"
    fd = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL |
                 getattr(os, "O_NOFOLLOW", 0), 0o600)
    try:
        with os.fdopen(fd, "wb") as output:
            output.write(MAGIC + salt)
            cipher = AESGCM(key)
            counter = 0
            while chunk := sys.stdin.buffer.read(CHUNK_SIZE):
                if counter >= 0xFFFFFFFF:
                    raise RuntimeError("VM state stream is too large")
                nonce = salt + counter.to_bytes(4, "big")
                aad = MAGIC + salt + counter.to_bytes(4, "big") + len(chunk).to_bytes(4, "big")
                encrypted = cipher.encrypt(nonce, chunk, aad)
                output.write(struct.pack(">I", len(encrypted)))
                output.write(encrypted)
                counter += 1
            nonce = salt + counter.to_bytes(4, "big")
            final_aad = MAGIC + salt + counter.to_bytes(4, "big") + b"FINAL"
            final_tag = cipher.encrypt(nonce, b"", final_aad)
            output.write(struct.pack(">I", len(final_tag)))
            output.write(final_tag)
            output.write(b"\0\0\0\0")
            output.flush()
            os.fsync(output.fileno())
        os.replace(temporary, output_path)
        directory_fd = os.open(os.path.dirname(output_path), os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(directory_fd)
        finally:
            os.close(directory_fd)
    except BaseException:
        try:
            os.unlink(temporary)
        except OSError:
            pass
        raise


def decrypt_stream(input_path, key):
    cipher = AESGCM(key)
    counter = 0
    with open(input_path, "rb") as source:
        if read_exact(source, len(MAGIC)) != MAGIC:
            raise RuntimeError("encrypted VM state has an invalid header")
        salt = read_exact(source, 8)
        final_seen = False
        while True:
            record_size = struct.unpack(">I", read_exact(source, 4))[0]
            if record_size == 0:
                if not final_seen:
                    raise RuntimeError("encrypted VM state is missing its final tag")
                if source.read(1):
                    raise RuntimeError("encrypted VM state has trailing data")
                sys.stdout.buffer.flush()
                return
            if record_size < 16 or record_size > MAX_RECORD or counter >= 0xFFFFFFFF:
                raise RuntimeError("encrypted VM state has an invalid record")
            if final_seen:
                raise RuntimeError("encrypted VM state has data after its final tag")
            encrypted = read_exact(source, record_size)
            plain_size = record_size - 16
            nonce = salt + counter.to_bytes(4, "big")
            aad = (MAGIC + salt + counter.to_bytes(4, "big") + b"FINAL"
                   if plain_size == 0 else
                   MAGIC + salt + counter.to_bytes(4, "big") +
                   plain_size.to_bytes(4, "big"))
            try:
                plaintext = cipher.decrypt(nonce, encrypted, aad)
            except Exception as exc:
                raise RuntimeError("encrypted VM state authentication failed") from exc
            if plain_size == 0:
                final_seen = True
            else:
                sys.stdout.buffer.write(plaintext)
            counter += 1


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("action", choices=("encrypt", "decrypt"))
    parser.add_argument("--key-file", required=True)
    parser.add_argument("--path", required=True)
    args = parser.parse_args()
    try:
        key = load_key(args.key_file)
        if args.action == "encrypt":
            encrypt_stream(args.path, key)
        else:
            decrypt_stream(args.path, key)
    except (OSError, RuntimeError, ValueError) as exc:
        print(f"Terminal9 VM state: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
