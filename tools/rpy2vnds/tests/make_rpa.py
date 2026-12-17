# Packs files into an RPA-3.0 archive the way Ren'Py's archiver does.
import os, sys, pickle, zlib, random
out, root = sys.argv[1], sys.argv[2]
key = 0x42424242
index = {}
with open(out, 'wb') as f:
    f.write(b'RPA-3.0 %016x %08x\n' % (0, key))
    for dp, dn, fn in os.walk(root):
        for n in sorted(fn):
            p = os.path.join(dp, n); rel = os.path.relpath(p, root).replace(os.sep, '/')
            data = open(p, 'rb').read()
            off = f.tell(); f.write(data)
            index[rel] = [(off ^ key, len(data) ^ key, b'')]
            f.write(b'Made with Ren\'Py.')
    io = f.tell()
    f.write(zlib.compress(pickle.dumps(index, 2)))
    f.seek(0); f.write(b'RPA-3.0 %016x %08x\n' % (io, key))
