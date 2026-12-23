### IEEE OUI Downloader

Download IEEE OUI lookup references
- reference: https://standards-oui.ieee.org/

The following files are created in the current directory, or in the folder given with `--dir`:
- oui.csv
- cid.csv
- iab.csv
- mam.csv
- oui36.csv

Each file is checked before it replaces an existing copy. If a download fails, the existing copy is kept, the remaining files are still downloaded, and the exit code is 1.

Temporary failures, such as a dropped connection or a busy server, are retried up to two times.

Files that have not changed since the last run are not downloaded again. A file is skipped only if its modification time and size match the server exactly, so each file gets the modification time reported by the server instead of the time of the download. Use `--force` to download everything again.

Each [release](https://github.com/jcole-sec/ieee_oui_downloader/releases) after 1.3.0 has a program for:
- Linux (Intel and AMD, 64-bit, needs libcurl 4): `ieee_oui_downloader`
- macOS 11 or later (Apple and Intel processors): `ieee_oui_downloader-macos`
- Windows 10 or later (64-bit): `ieee_oui_downloader.exe`

On Linux and macOS, make the program executable after the download with `chmod +x`. The programs are not signed, so macOS and Windows may warn about them. On macOS, `xattr -d com.apple.quarantine ieee_oui_downloader-macos` removes the block. Each program comes with a `.sha256` file to check the download.

To compile it yourself instead (needs libcurl):
```
apt install libcurl4-openssl-dev
gcc -o ieee_oui_downloader ieee_oui_downloader.c -lcurl
```

Run:
```
./ieee_oui_downloader
```

Look up who a MAC address is registered to, using the downloaded files (no network access):
```
$ ./ieee_oui_downloader --lookup 28:6F:B9:12:34:56
Nokia Shanghai Bell Co., Ltd.
  Block:   28:6F:B9 (MA-L, 24 bits)
  Address: No.388 Ning Qiao Road,Jin Qiao Pudong Shanghai Shanghai   CN 201206
```

The address can use colons, hyphens, dots or no separators, and may be shortened to its first 6 or more digits. The smallest registered block that contains it is shown. The exit code is 0 if an owner was found, 1 if not, and 2 on an error.

Several addresses can be looked up at once. With `-`, they are read from standard input, one per line:
```
./ieee_oui_downloader --lookup 28:6F:B9:12:34:56 08:00:30:00:00:01
./ieee_oui_downloader --lookup - < addresses.txt
```

Each address is then shown above its owner. The exit code is 2 if there was any error, otherwise 1 if any address was not found.

For other programs, `--format csv` or `--format json` prints one row or object per owner:
```
$ ./ieee_oui_downloader --format csv --lookup 28:6F:B9:12:34:56 02:00:00:00:00:01
entered,status,block,bits,registry,owner,address
"28:6F:B9:12:34:56","found","28:6F:B9",24,"MA-L","Nokia Shanghai Bell Co., Ltd.","No.388 Ning Qiao Road,Jin Qiao Pudong Shanghai Shanghai   CN 201206"
"02:00:00:00:00:01","locally administered",,,,,
```

The status is `found`, `not registered`, `locally administered` (such as a randomized address), `divided` (the block is divided into smaller ones, enter the full address) or `invalid`. The exit codes are the same as without `--format`.

To keep the files in another folder, which must exist (this also works with `--lookup`):
```
./ieee_oui_downloader --dir /var/lib/oui
```

To download from a mirror with the same layout:
```
./ieee_oui_downloader --base-url https://mirror.example.com
```

`--help` lists all options.

Publish a release (tests, builds and publishes from `main`; `bump` is none, patch, minor or major):
```
gh workflow run release.yml -f bump=patch
gh workflow run release.yml -f bump=patch -f dry_run=true
```

If a run pushed the version tag but could not publish the release, run it again with `bump=none` to finish that release.

Test (uses a local server, needs Python 3):
```
python3 tests/test_downloader.py ./ieee_oui_downloader
```
