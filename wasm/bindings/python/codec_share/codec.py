# =======================================================================================
# codec: the codec-share WebAssembly module (wasm/codec-share.wasm), run with wasmtime
#
#   codec  = Codec.default()
#   frames = codec.encode(data, stamp, needed=2, total=3)   # any 2 of the 3 frames ...
#   data   = codec.decode(frames[1:], stamp, needed=2)      # ... give the data back
#
#   in steps, one frame at a time:
#
#   encoder = Encoder(data, stamp, needed=100)
#   frame   = encoder.pop()                       # a new frame each time, as many as wanted
#   decoder = Decoder(stamp, needed=100)
#   while not decoder.push(encoder.pop()): ...    # True once they are enough
#   data    = decoder.pop()
# =======================================================================================
import weakref
from pathlib import Path

from wasmtime import Engine, Linker, Module, Store, WasiConfig

_HERE = Path(__file__).resolve().parent

# packaged next to this file, or the committed module when running from the sources
WASM = next(
    (path for path in (_HERE / 'codec-share.wasm', _HERE.parents[2] / 'codec-share.wasm')
     if path.exists()),
    _HERE / 'codec-share.wasm')


# =======================================================================================
# errors
# =======================================================================================
class CodecError(Exception):
    """base of the codec-share errors"""


class NotEnoughShares(CodecError):
    """fewer independent frames (shares) than needed to decode"""


class WrongStamp(CodecError):
    """the frames do not decode with this stamp (or pin), or are corrupted"""


# =======================================================================================
# codec
# =======================================================================================
class Codec:
    """the WebAssembly codec: stamps, encode and decode"""

    # stamp kinds
    SPARSE, STREAM, MESSAGE, FULL = range(4)
    # limits
    MAX_NEEDED, MAX_TOTAL = 128, 255

    _ERRORS = {
        -1: (CodecError, 'invalid arguments'),
        -2: (NotEnoughShares, 'not enough independent frames'),
        -3: (WrongStamp, 'frames do not decode with this stamp'),
        -4: (CodecError, 'output buffer too small'),
    }
    _default = None

    @classmethod
    def default(cls):
        """codec of the packaged module, created once"""
        if cls._default is None:
            cls._default = cls()
        return cls._default

    def __init__(self, wasm=WASM):
        engine = Engine()
        self._store = Store(engine)
        self._store.set_wasi(WasiConfig())  # only random_get is used, for the coding seeds
        linker = Linker(engine)
        linker.define_wasi()
        instance = linker.instantiate(self._store, Module.from_file(engine, str(wasm)))
        exports = instance.exports(self._store)
        exports['_initialize'](self._store)
        self._memory = exports['memory']
        self._fn = {name: exports[f'cs_{name}'] for name in (
            'alloc', 'free', 'stamp_size', 'stamp', 'frame_size', 'encode', 'decode',
            'encoder_new', 'encoder_pop', 'encoder_free',
            'decoder_new', 'decoder_push', 'decoder_size', 'decoder_pop', 'decoder_free')}
        self.stamp_size = self._call('stamp_size')

    # -----------------------------------------------------------------------------------
    # interface
    # -----------------------------------------------------------------------------------
    def stamp(self, seed, kind=MESSAGE):
        """stamp (raw bytes) generated from a 64 bits seed"""
        with self._buffer(self.stamp_size) as out:
            self._check(self._call('stamp', kind, seed & (2**64 - 1), out.ptr))
            return out.read(self.stamp_size)

    def encode(self, data, stamp, needed, total):
        """codes data in total frames, any needed independent frames decode it"""
        stamp = self._stamp(stamp)
        frame = self._check(self._call('frame_size', len(data), needed))
        size = frame * total
        with self._buffer(stamp) as s, self._buffer(data) as d, self._buffer(size) as out:
            frame = self._check(
                self._call('encode', s.ptr, d.ptr, len(data), needed, total, out.ptr, size))
            raw = out.read(size)
        return [raw[i:i + frame] for i in range(0, size, frame)]

    def decode(self, frames, stamp, needed):
        """data back from frames encoded with the same stamp"""
        stamp = self._stamp(stamp)
        frames = list(frames)
        if not frames or len({len(f) for f in frames}) != 1:
            raise CodecError('frames must have the same size')
        data = b''.join(frames)
        with self._buffer(stamp) as s, self._buffer(data) as d, self._buffer(len(data)) as out:
            size = self._check(self._call(
                'decode', s.ptr, d.ptr, len(frames[0]), len(frames), needed, out.ptr, len(data)))
            return out.read(size)

    # -----------------------------------------------------------------------------------
    # helpers
    # -----------------------------------------------------------------------------------
    def _stamp(self, stamp):
        stamp = bytes(stamp)
        if len(stamp) != self.stamp_size:
            raise WrongStamp(f'a stamp has {self.stamp_size} bytes, got {len(stamp)}')
        return stamp

    def _call(self, name, *args):
        return self._fn[name](self._store, *args)

    def _check(self, result):
        if result < 0:
            kind, message = self._ERRORS.get(result, (CodecError, f'error {result}'))
            raise kind(message)
        return result

    def _buffer(self, init):
        return _Buffer(self, init)


class Encoder:
    """data ready to be coded: any needed independent frames decode it"""

    def __init__(self, data, stamp, needed, codec=None):
        self._codec = codec = codec or Codec.default()
        self.needed = needed
        self.frame_size = codec._check(codec._call('frame_size', len(data), needed))
        with codec._buffer(codec._stamp(stamp)) as s, codec._buffer(data) as d:
            self._ref = codec._check(codec._call('encoder_new', s.ptr, d.ptr, len(data), needed))
        weakref.finalize(self, codec._call, 'encoder_free', self._ref)

    def pop(self):
        """a new coded frame"""
        return self.pop_many(1)[0]

    def pop_many(self, total):
        """total new coded frames"""
        size = self.frame_size
        frames = []
        while len(frames) < total:
            count = min(total - len(frames), Codec.MAX_TOTAL)
            with self._codec._buffer(size * count) as out:
                self._codec._check(
                    self._codec._call('encoder_pop', self._ref, count, out.ptr, size * count))
                raw = out.read(size * count)
            frames += [raw[i:i + size] for i in range(0, len(raw), size)]
        return frames

    def __iter__(self):
        """coded frames without end"""
        while True:
            yield self.pop()


class Decoder:
    """takes coded frames one by one, until they are enough to give the data back"""

    def __init__(self, stamp, needed, codec=None):
        self._codec = codec = codec or Codec.default()
        self._raw = codec._stamp(stamp)
        self._ref = None  # created with the first frame, that tells the frame size
        self.needed = needed
        self.frame_size = None
        if not 1 <= needed <= Codec.MAX_NEEDED:
            raise CodecError(f'needs 1 <= needed <= {Codec.MAX_NEEDED}')

    def push(self, frame):
        """adds a coded frame, returns True when there are enough"""
        codec, frame = self._codec, bytes(frame)
        if self._ref is None:
            with codec._buffer(self._raw) as s:
                self._ref = codec._check(
                    codec._call('decoder_new', s.ptr, self.needed, len(frame)))
            weakref.finalize(self, codec._call, 'decoder_free', self._ref)
            self.frame_size = len(frame)
        if len(frame) != self.frame_size:
            raise CodecError('frames must have the same size')
        with codec._buffer(frame) as f:
            codec._check(codec._call('decoder_push', self._ref, f.ptr, 1))
        return self.full

    def __len__(self):
        """independent frames so far"""
        return 0 if self._ref is None else self._codec._check(
            self._codec._call('decoder_size', self._ref))

    @property
    def full(self):
        return len(self) >= self.needed

    def pop(self):
        """the data"""
        if not self.full:
            raise NotEnoughShares(f'{self.needed} independent frames are needed, got {len(self)}')
        size = self.needed * self.frame_size
        with self._codec._buffer(size) as out:
            return out.read(self._codec._check(
                self._codec._call('decoder_pop', self._ref, out.ptr, size)))


class _Buffer:
    """block of the wasm memory, initialized with bytes or sized with an int"""

    def __init__(self, codec, init):
        self._codec = codec
        size = init if isinstance(init, int) else len(init)
        self.ptr = codec._call('alloc', size)
        if not self.ptr:
            raise MemoryError('wasm allocation failed')
        if not isinstance(init, int) and init:
            codec._memory.write(codec._store, bytes(init), self.ptr)

    def read(self, size):
        return bytes(self._codec._memory.read(self._codec._store, self.ptr, self.ptr + size))

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self._codec._call('free', self.ptr)
