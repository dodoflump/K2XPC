# Texture packs
A pack is a folder of pictures that are shown in the place of the game's textures. The game's files and its memory stay as they are. Code: `runtime/src/gpu/texture_pack.cpp`.

**A pack holds nothing of the game if it was drawn from scratch. One made from the game's textures, also by enlarging them, still contains the game's pictures: do not pass it on. Share the tool or the recipe instead.**

## Using a pack
Put its folder into `userdata/texture_packs`, so that the files are in `userdata/texture_packs/NAME/*.dds`, and choose it with TEXTURE PACK on the page GRAPHICS, also while playing. OFF, the default, is the game's own textures; NOT AVAILABLE means that there are no folders. Of long names the start is shown, with a number in front if two look alike.
The game's own texture shows until a file has been read, so a wall may turn sharper a moment after it came into view. Files with a fault are left out; `k2xpc.log` says which and why.

## Making one
1. Save the game's textures. Make an empty folder and start the game with `KZ_TEX_DUMP` set to it, in PowerShell: `$env:KZ_TEX_DUMP = 'C:/some/folder'`, then start `K2XPC.exe` from there. The textures that are drawn are written once (again if one is met with more levels), so go where you want to change something. The game is slower meanwhile. Use a new folder each time, because `textures.csv` is written anew, and afterwards `Remove-Item Env:KZ_TEX_DUMP`. `textures.csv` lists them; `srgb` is 1 for colour pictures and 0 for numbers such as normals and masks; `saved` is 0 for what was only listed. Changing the latter needs care.
2. Change the picture and save it **under the same name** in the pack's folder. The name, `HASH_WIDTHxHEIGHT_FORMAT.dds`, is how the texture is found: a hash of its largest level, its size and its format. Size and format in the name stay those of the game's texture, whatever is in your file.
3. What a file may be:
   - 1, 2, 4 or 8 times the width and the height of the texture, at most 8192, and at most 88 MiB for the whole file
   - BC1, BC2, BC3, BC7 or uncompressed B8G8R8A8, whatever the texture itself is; one flat picture, its rows and levels without gaps
   - with all smaller levels (mipmaps) down to 1x1. It is also shown without them, but flickers at a distance
4. Set TEXTURE PACK to OFF and back to see changed and added files, without starting the game again.

**Format.** BC1 takes half as much as BC7 and is fine for most of this game's muted surfaces. BC7 is better for smooth gradients, lettering and soft transparency (there it is as large as BC3).

| One 4096x4096 picture with its levels | MiB on the card, about |
|---|---|
| BC1 | 11 |
| BC2, BC3, BC7 | 21 |
| B8G8R8A8 | 85 |

**Memory.** A pack may use a quarter of the card's memory. Where the driver says how much is left, it also stops when less than about 600 MiB would stay free. Beyond that the pictures that were not drawn for the longest time make room; if all are in use, the game's own textures show for the rest. `KZ_TEX_PACK_MB=n` sets another limit, in MiB. If the card has no memory for a picture, the game's own texture stays.

Not replaced: textures of 1 KB or less (light probes), cube and volume textures, and what the game draws itself.

## File names, version 1
`HASH_WIDTHxHEIGHT_FORMAT.dds`, for example `5E08148FBEB6CE23_1024x1024_86.dds`. Width, height and format are those of the game's texture: format `85` is B8G8R8A8, `86` BC1, `87` BC2, `88` BC3. HASH is made of the largest level alone, as the blocks (or B, G, R, A bytes) stand in a DDS file: rows from top to bottom without padding. 64 bits, 16 hexadecimal digits. Capitals or not does not matter in a pack.
All numbers have 64 bits and wrap around; `mix(a, b)` is the 128-bit product of `a ^ A0761D6478BD642F` and `b ^ E7037ED1A0B428DB`, its high half XOR its low half.
1. With n bytes: h0 = n, h1 = n ^ 9E3779B97F4A7C15, h2 = n * 3, h3 = NOT n.
2. For each 64 bytes, the last ones filled up with zeros, read as eight little-endian numbers v0 to v7: for k = 0 to 3, hk = mix(hk ^ v(2k), v(2k+1)) + k.
3. The hash is mix(h0 ^ h1, h2 ^ h3) ^ h3.

To check a tool: the 32 bytes 0, 1, 2 ... 31 give `CABE7DEB95012EBB`, the 100 bytes 0 to 99 give `10B3C4DDBD8DE4CB`. This stays as it is, so that packs keep working; the same picture in another region's game has the same name. Two textures with the same largest level, size and format share one file.

## For tests
`KZ_TEX_PACK=folder` shows a pack from anywhere, whatever the menu says.
