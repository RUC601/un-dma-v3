# Offline Map Collision Meshes (`assets/maps`)

Mode 3 (`HybridEmbree`) loads offline `OWTR` v1 static collision meshes from this directory at runtime.

- Expected filename pattern: `<HEX4>_<map_name>.tri` (for example `0688_practice_range.tri`, `00D4_kings_row.tri`), matching the low 24-bit map resource ID (`0x0688`, `0x00D4`, etc.).
- Lookup order when `UN_DMA_MAP_GEOMETRY_DIR` is unset:
  1. `<exeDir>/assets/maps/` (portable / release startup directory)
  2. `<exeDir>/../assets/maps/` and `<exeDir>/../../assets/maps/` (development build tree)
  3. `./assets/maps/` (current working directory fallback)
- `.tri` files (~1.25 GB across 320 maps) are ignored by Git (`assets/maps/*` in `.gitignore`). Extract them locally with the map collision extractor and place the resulting `*.tri` files into this folder.
