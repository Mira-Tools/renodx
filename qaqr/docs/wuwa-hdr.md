# Wuthering Waves HDR component

`wuwa-hdr` is the `wutheringwaves` add-on of RenoDX with two additions of this fork, both in `qaqr/wuwa`: it finds
its shaders again after a game update, and it leaves the picture alone until it has found them.

## What it needs

- The DirectX 12 mode of the game. Every replacement in `src/games/wutheringwaves` is a `ps_6_0` shader. On
  DirectX 11 the add-on loads, says so in the log and changes nothing.
- A ReShade with full add-on support whose API version is not older than the one of `external/reshade`. The package
  holds only the add-on and licenses; the manager installs ReShade.
- HDR switched on in Windows. The add-on does not check it.

## Finding the shaders

RenoDX knows a shader by the CRC-32 of its container. That container also lists every member of each uniform buffer
the shader declares, used or not. From game version 3.4 to 3.5 and from 3.5 to 3.6 the final pass got a new hash for
no other reason: the decompiled bodies are the same, token by token.

`shapes.cjs` therefore describes each replaced shader by what it uses, taken from its decompiled source:

- the texture, sampler and constant buffer registers it binds;
- every constant it reads, by buffer, row and component (about 100 for a final pass, 160 for a color table);
- the numbers written in it.

`shape.hpp` reads the same from the DXIL of the shaders the game creates. A shader is taken for a known one when the
registers and constants are exactly equal and the numbers agree: at least 90 % for the final passes and color tables,
where the replacement's author changed a few, all of them for the rest. It then gets the replacement of the newest
known version. The interface shaders read `TranslucentBasePass`, whose layout does move between versions, so most of
them are only found again if that buffer kept its layout. They fade texts and the HUD and matter to nothing else.

## When it changes the picture

The color table and the final pass only fit together when both are replaced, and render targets have to be widened when
they are created, before any shader is seen. So each game version starts out watched:

1. `State=0`: only new pixel shaders are looked at. No swap chain, target, root signature or shader is touched.
2. Once a color table and a final pass are known, `State=1` is written and HDR starts with the next start of the game.
3. While the game then draws a final pass that is close to a known one but not equal, or 30 color tables in a row and
   no known final pass, tone mapping is the game's own (still inside the HDR swap chain). It comes back with the next
   known final pass. If 300 such frames went by and a known one was never drawn, `State=2` keeps the add-on out of
   the next starts.

The answer is stored in the global `ReShade.ini`, section `[MIRA_WUWA_HDR]`, together with an identity made of the
game executable's build stamp and the list of known shaders. A new game or a new add-on asks again.

| Key | Meaning |
| --- | --- |
| `Game` | what `State` belongs to |
| `State` | 0 watching, 1 HDR from the next start, 2 not supported |
| `SaveUnknown` | 1 writes unknown final passes to `wuwa-hdr-unknown` beside the add-on, for adding them to `src/games/wutheringwaves` |

## In the log

Lines of `ReShade.log` starting with `Mira HDR:`

- `game …, looking for its shaders, the picture stays as it is` / `HDR on` / `not supported, …`: this start.
- `0x…: known final pass` and `0x…: the final pass 0x… under a new name`: found by hash, found by shape.
- `0x… looks like a final pass but is not known: closest to 0x…, 97% of the constants and 99% of the numbers`: a pass
  the game changed. Its bytecode is what a new replacement has to be written from.
- `the game draws a final pass that is not known` and `no known final pass was drawn`: step 3 above.

## Next to wwmi-dx12

Both add-ons sit in one ReShade. If `wwmi_dx12.addon64` is loaded or lies beside this add-on:

- the swap chain defaults to scRGB in compatibility mode. At present the finished frame is put into the back buffer
  first, then wwmi-dx12 draws on it, then the frame is turned into HDR. The menus mods draw there get the brightness
  of the game's interface. It costs two full-screen copies a frame. A saved `Upgrade_UseSCRGB` or
  `Upgrade_SwapChainCompatibility` wins over the default; without them those menus are not in the picture;
- the interface replacements are left out, because they would replace the text shader wwmi-dx12 cuts the UID from.

What a mod draws on the back buffer in the middle of a frame (`bb` in a section that runs at a draw) is not in the
picture: the game's own drawing goes to RenoDX's copy, and that is what ends up on the screen.

## Tests

`qaqr/tests/wuwa_shape.cjs` rebuilds the game's shaders from the decompiled sources with the replacement's edits
undone, also with a longer `View` buffer and with a second compiler, and checks what each is taken for.
`qaqr/tests/wuwa_smoke.cjs` runs the built add-on in ReShade inside a small program on a hidden desktop and compares
the presented pictures, with both DirectX versions and both swap chain modes. Neither needs the game.
