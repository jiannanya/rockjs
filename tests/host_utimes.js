// Only the private fixture in the test build directory is modified.
// The Windows CRT exposes whole seconds for both _wutime64 and _wstat64.
const file = "编辑 时间.txt";
const accessed = 1710000000000;
const modified = 1711000000000;
if (os.utimes(file, accessed, modified) !== 0)
    throw new Error("cannot set timestamps on a Unicode path");
const [info, error] = os.stat(file);
if (error !== 0 || info.mtime !== modified)
    throw new Error("modification time did not round-trip");
if (!(os.utimes("not-a-file/missing", accessed, modified) < 0))
    throw new Error("utimes must return a negative errno on failure");
