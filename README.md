# Ark SE

Ark SE is a fork of [Ark](https://apps.kde.org/ark/), the KDE archive manager. It has the same interface with a faster backend.

- Creating zip and tar.gz archives uses every processor core.
- Extracting a zip uses every processor core.
- Compressed tar archives are unpacked in one pass instead of two.
- Progress moves inside large files, and also shows for 7z archives.
- Errors while creating an archive are shown.
- Broken links are kept in tar archives.

It is based on Ark 26.12.0 and takes its place when installed. The command is still `ark`, and settings, file associations and the Dolphin menus keep working.

## Build

You need CMake, Ninja, Extra CMake Modules, Qt 6, KDE Frameworks 6, libarchive, libzip and zlib.

```bash
cmake -B build -G Ninja -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_DOC=OFF
cmake --build build
sudo cmake --install build
```

The original readme, with the list of supported formats, is in [OLD_README.md](OLD_README.md).
