# Builds a tiny Ren'Py game without Ren'Py: a synthetic script.rpyc (legacy single zlib blob,
# Ren'Py 7 style dict states) plus a 4x4 room.png. Usage: make_synthetic.py <game dir>
import os, struct, sys, types, pickle, zlib
renpy = types.ModuleType('renpy'); ast = types.ModuleType('renpy.ast')
sys.modules['renpy'] = renpy; sys.modules['renpy.ast'] = ast; renpy.ast = ast
class PyExpr(str):
    def __new__(cls, s, fn, ln): o = str.__new__(cls, s); o.filename = fn; o.linenumber = ln; return o
    def __getnewargs__(self): return (str(self), self.filename, self.linenumber)
PyExpr.__module__ = 'renpy.ast'; ast.PyExpr = PyExpr
class PyCode:
    def __init__(s, src): s.src = src
    def __getstate__(s): return (1, PyExpr(s.src, 'game/s.rpy', 1), ('game/s.rpy', 1), 'exec')
    def __setstate__(s, st): pass
PyCode.__module__ = 'renpy.ast'; ast.PyCode = PyCode
def node(name):
    c = type(name, (), {}); c.__module__ = 'renpy.ast'; setattr(ast, name, c)
    def mk(**kw):
        o = c(); o.__dict__.update(kw); o.linenumber = 1; o.filename = 'game/s.rpy'; return o
    return mk
Say, Label, Jump, Call, Return, Menu, If, While, Python, Init, Define, Image, Scene, Show, Hide, With = map(node,
 'Say Label Jump Call Return Menu If While Python Init Define Image Scene Show Hide With'.split())
def say(t, who=None): return Say(who=who, what=t, with_=None, attributes=None)
def py(s): return Python(code=PyCode(s), hide=False)
E = lambda s: PyExpr(s, 'game/s.rpy', 1)
stmts = [
 Init(block=[Define(varname='e', store='store', code=PyCode('Character("Eileen", image="eileen")'))], priority=0),
 Init(block=[Image(imgname=('bg','room'), code=PyCode('"room.png"'))], priority=0),
 Label(name='start', parameters=None, block=[
   Scene(imspec=(('bg','room'), None, None, [], None, None, []), layer=None, atl=None),
   py('n = 0\npoints += 2\nname = "Ann"'),
   While(condition=E('n < 3'), block=[py('n += 1'), say('loop [n]')]),
   Call(label='sub', expression=False, arguments=None),
   say('back from sub, [name] has [points] points', 'e'),
   If(entries=[(E('points > 5 and not flag'), [say('big')]), (E('points == 2 or flag'), [say('two')]), (E('True'), [say('other')])]),
   Menu(items=[('Pick', 'True', None), ('A', 'True', [Call(label='sub', expression=False, arguments=None), say('A done')]), ('B', 'True', [say('B chosen'), Jump(target='other', expression=False)])], set=None, with_=None),
   say('after menu'),
   Return(expression=None)]),
 Label(name='sub', parameters=None, block=[say('in sub'), Call(label='other', expression=False, arguments=None), say('sub again'), Return(expression=None)]),
 Label(name='other', parameters=None, block=[say('in other 100% $5'), Return(expression=None)]),
]
out = sys.argv[1]
os.makedirs(out, exist_ok=True)
open(os.path.join(out, 'script.rpyc'), 'wb').write(zlib.compress(pickle.dumps(({'version': 7}, stmts), 2)))
def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
pix = zlib.compress((b'\x00' + b'\x40' * 12) * 4)
png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', 4, 4, 8, 2, 0, 0, 0)) + chunk(b'IDAT', pix) + chunk(b'IEND', b'')
open(os.path.join(out, 'room.png'), 'wb').write(png)
