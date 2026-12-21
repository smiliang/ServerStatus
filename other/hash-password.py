#!/usr/bin/env python3
"""Print a $sha256$ password hash for server/config.json.

Usage:  python3 other/hash-password.py 'your-password'
Paste the output as the entry's "password" value. Clients keep sending
the plaintext password; sergate verifies it against the hash.
"""
import hashlib
import secrets
import sys


def main():
    if len(sys.argv) != 2:
        print("Usage: hash-password.py <password>", file=sys.stderr)
        return 1
    salt = secrets.token_bytes(16)
    digest = hashlib.sha256(salt + sys.argv[1].encode()).hexdigest()
    print(f"$sha256${salt.hex()}${digest}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
