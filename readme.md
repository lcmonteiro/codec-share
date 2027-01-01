# Codec Share

![fusion](doc/codec-share.svg)

## WebAssembly

```
wasm/
  codec_share.cpp        C interface of the codec, built as a WASI reactor
  build.sh               builds codec-share.wasm (wasi-sdk 25)
  codec-share.wasm       the committed build, shared by every binding
  bindings/
    python/              codec_share python package and codec-share command
```

The module exposes a flat C interface, so any WebAssembly runtime can load it:

| function | description |
| --- | --- |
| `cs_stamp(kind, seed, out)` | stamp (256 densities) generated from a seed |
| `cs_frame_size(size, needed)` | size of each coded frame |
| `cs_encode(stamp, data, size, needed, total, out, cap)` | `data` split in `needed` frames, coded in `total >= needed` frames (`needed` up to 128, `total` up to 255) |
| `cs_decode(stamp, frames, frame, count, needed, out, cap)` | data back from any `needed` independent frames |
| `cs_encoder_new(stamp, data, size, needed)` | encoder of `data`, or an error (negative) |
| `cs_encoder_pop(encoder, total, out, cap)` | `total` new frames (up to 255), as many times as wanted |
| `cs_decoder_new(stamp, needed, frame)` | decoder of frames with `frame` bytes, or an error (negative) |
| `cs_decoder_push(decoder, frames, total)` | adds frames, returns how many are independent: complete at `needed` |
| `cs_decoder_size(decoder)` | independent frames so far |
| `cs_decoder_pop(decoder, out, cap)` | the data, once complete |
| `cs_encoder_free(encoder)`, `cs_decoder_free(decoder)` | release them |
| `cs_alloc(size)`, `cs_free(ptr)` | memory to pass data in and out |

Up to 16 needed frames, every coded frame merges all the data frames. Above that it merges at
least a quarter of them (and never less than 16), and a group of exactly `needed` frames can be
dependent now and then (about 4 in 1000 with 100): take one or two more to decode.

Encoded data carries its length and a checksum, so frames decoded with a different stamp
fail instead of returning garbage.

**`wasm/codec-share.wasm` is committed**: bindings and other projects take it as is, no
toolchain needed. It must be rebuilt with every change of the sources: CI rebuilds it and
fails when the committed one differs (the build is reproducible with the pinned wasi-sdk),
and keeps the rebuilt module as the `codec-share-wasm` artifact.

```bash
WASI_SDK_PATH=/path/to/wasi-sdk-25.0 ./wasm/build.sh   # -> wasm/codec-share.wasm
```

### Python binding

`wasm/bindings/python` is the `codec-share` python package: the module run with
[wasmtime](https://pypi.org/project/wasmtime/), share files on top of it, and the
`codec-share` command ([click](https://click.palletsprojects.com)).

```python
from codec_share import Stamp, split, join, split_file, load, edit

stamp  = Stamp.from_pin('4821')                  # or Stamp.random(), Stamp.load(path)
shares = split(data, stamp, total=3, needed=2)   # any 2 of the 3 shares ...
data   = join(shares[1:], stamp)                 # ... give the data back

split_file('config.yml', stamp)                  # config.yml/ 1.share 2.share 3.share
data   = join(load(['config.yml']), stamp)       # a folder stands for its shares
edit(['config.yml'], stamp)                      # edit in place, see below
```

The same frame by frame, when they come one at a time or their number is not known before:

```python
from codec_share import Encoder, Decoder

encoder = Encoder(data, stamp, needed=100)
decoder = Decoder(stamp, needed=100)
while not decoder.push(encoder.pop()):           # each pop is a new frame
    pass
data    = decoder.pop()
```

| name | what it is |
| --- | --- |
| `Encoder` | coded frames of some data, without end: `pop`, `pop_many`, or iterate |
| `Decoder` | `push` frames until it returns `True`, then `pop` the data; `len` is the progress |
| `Stamp` | the secret shaping the coding: `from_pin`, `random`, `load`, `save` |
| `Share` | one share: `needed`, `total`, `index`, `split_id`, `frame`; `parse`, `load`, `save` |
| `split`, `join` | data to shares, shares to data |
| `split_file` | a file to a folder of shares, checked before the file is removed |
| `save`, `load`, `expand` | share files (`<prefix>.<index>.share`), or folders of shares |
| `edit` | the file of some shares, edited in place |
| `Codec` | the WebAssembly module: `stamp`, `encode`, `decode` |
| `NotEnoughShares`, `WrongStamp`, `InvalidShare` | errors, all `CodecError` |

```bash
codec-share split config.yml                 # asks a pin, config.yml/ {1,2,3}.share, any 2 join
codec-share split config.yml -n 4 -k 3       # 4 shares, any 3 join
codec-share split config.yml -o backup       # shares in backup/, config.yml kept
codec-share stamp my.stamp                   # random stamp file, instead of a pin (--stamp)
codec-share join config.yml > plain.yml      # a folder, or share files
codec-share edit config.yml
```

`split` writes the shares aside first, joins every group of `needed` shares back from disk
and compares it with the file; only then the file is wiped (overwritten and removed) and
replaced by the folder of the same name. Any failure leaves the file untouched.

`edit` joins the file in a private temporary folder (memory backed when there is one) and
opens it in an editor (`-e`, else `$VISUAL`, `$EDITOR`). When the editor closes with
changes, the file is split again over all its shares (the siblings named alike too, same
`needed` and `total`), and the plain file is wiped and
removed in any case. The editor must only return once the file is closed (`code --wait`,
`subl -w`...). The pin is read from `$CODEC_SHARE_PIN` when set.

Tools run the same `main` command under their own name, pin variable and file validation:

```python
from codec_share.cli import Options, main

main(prog_name='mytool-share', obj=Options(pin_envvar='MYTOOL_PIN', validate=check))
```

```bash
cd wasm/bindings/python
pip install wasmtime click
python -m unittest discover -s tests
```

### Release

Each `v<version>` tag (matching `wasm/bindings/python/pyproject.toml`) publishes the python
wheel as a GitHub release asset, so projects depend on it without git or a wasm toolchain:

```toml
# pyproject.toml of the consumer (uv)
dependencies = ["codec-share"]

[tool.uv.sources]
codec-share = { url = "https://github.com/lcmonteiro/codec-share/releases/download/v0.1.0/codec_share-0.1.0-py3-none-any.whl" }
```

To release: bump `version`, merge, then `git tag v<version> && git push origin v<version>`.

Mind that the coding is linear and the stamp only shapes the coefficients: it hides the
data from a casual reader, it is **not** encryption (a wrong stamp even opens the shares
now and then). Encrypt first when the data must stay secret.
