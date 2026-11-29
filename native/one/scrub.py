"""scrub.py - tester builds must not carry the builder's user name (it is in the driver's and VMA's assert paths,
/home/<user>/...). Same-length replacement, so nothing moves.
  python3 scrub.py <in> <out> <user>   copy <in> to <out> with /home/<user>/ -> /home/xxxx/
  python3 scrub.py --check <file> <user>  exit 1 if <user> is a path component anywhere in <file> (any case)"""
import sys

if sys.argv[1] == "--check":
    data, user = open(sys.argv[2], "rb").read().lower(), sys.argv[3].lower().encode()
    # as a path component (/user/ or \\user\\), not as a bare substring: a short name is otherwise found inside
    # unrelated strings (a four-letter name can sit inside the driver's "SpvOpNodePayloadAMDX")
    forms = [b"/" + user + b"/", b"\\" + user + b"\\"]
    n = sum(data.count(f) + data.count(f.decode().encode("utf-16-le")) for f in forms)
    print("scrub check: %s %s" % (sys.argv[2].rsplit("/", 1)[-1], "clean" if n == 0 else "STILL HAS THE USER NAME x%d" % n))
    sys.exit(1 if n else 0)
src, dst, user = sys.argv[1], sys.argv[2], sys.argv[3].encode()
data = open(src, "rb").read()
old, new = b"/home/" + user + b"/", b"/home/" + b"x" * len(user) + b"/"
print("scrub: %d paths in %s" % (data.count(old), src.rsplit("/", 1)[-1]))
open(dst, "wb").write(data.replace(old, new))
