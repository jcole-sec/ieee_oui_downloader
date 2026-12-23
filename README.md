### IEEE OUI Downloader

Download IEEE OUI lookup references
- reference: https://standards-oui.ieee.org/

The following files are created in the current directory:
- oui.csv
- cid.csv
- iab.csv
- mam.csv
- oui36.csv

Each file is checked before it replaces an existing copy. If a download fails, the existing copy is kept, the remaining files are still downloaded, and the exit code is 1.

Temporary failures, such as a dropped connection or a busy server, are retried up to two times.

Files that have not changed since the last run are not downloaded again. A file is skipped only if its modification time and size match the server exactly, so each file gets the modification time reported by the server instead of the time of the download. Use `--force` to download everything again.

Note: need to have libcurl installed for compilation

Compile:
```
apt install libcurl4-openssl-dev
gcc -o ieee_oui_downloader ieee_oui_downloader.c -lcurl
```

Run:
```
./ieee_oui_downloader
```

To download from a mirror with the same layout:
```
./ieee_oui_downloader --base-url https://mirror.example.com
```

Publish a release (tests, builds and publishes from `main`; `bump` is none, patch, minor or major):
```
gh workflow run release.yml -f bump=patch
gh workflow run release.yml -f bump=patch -f dry_run=true
```

Test (uses a local server, needs Python 3):
```
python3 tests/test_downloader.py ./ieee_oui_downloader
```
