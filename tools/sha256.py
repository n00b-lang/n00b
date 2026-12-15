import hashlib
import sys

digest = hashlib.sha256()
while True:
    block = sys.stdin.buffer.read(1024 * 1024)
    if not block:
        break
    digest.update(block)
sys.stdout.write(digest.hexdigest() + "\n")
