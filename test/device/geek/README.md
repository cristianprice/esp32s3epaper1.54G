# ESP32-S3-GEEK device tests

Run them from the host on the GEEK's LAN. They also work on the e-paper board, except where noted.

| Script | What it checks |
|---|---|
| `geek_suite.sh <ip>` | The whole GEEK run: feature gating (REST 501, MCP tool errors, the live-listen WebSocket, `board.features`), ENTITY-MIB and sensor rows, `ssAudioState`, then `core_checks.py`, `conn_close.py`, `twreuse.py`, SNMP 02/03/04/13/09, the HTTP simulator, `geek_sd.py` and `geek_img.py`. Prints memory after each step. Run `../snmp/01_users.sh` first, so that 03 and 04 have their users. |
| `geek_sd.py <ip> [--size-mb 50] [--skip-big]` | TF card: info and CID; the standard folders; mkdir, list, rename and delete over REST; path traversal (REST and MCP); a 50 MB REST PUT/GET and FTP STOR/RETR with sha256 comparison and throughput; the MCP `sd_*` tools, including a chunked `sd_write` and `sd_read`; unmount and remount. |
| `geek_img.py <ip> <outdir>` | Image pipeline: JPEG (8 MP, plus two that must be refused), PNG with alpha and BMP from the card; a dry run of a raw body; colour drawing; a bad colour. Saves the device's preview PNGs. Needs Pillow. |
| `geek_http.sh <ip>` | HTTP(S) simulator: creates and selects the `/http/lab` profile (routes and `www/`); checks routes, 404, a 300 KB static file over HTTP and HTTPS (sha256), and the TLS timing and SANs. |
| `geek_worst.py <ip>` | PSRAM worst cases: the largest accepted JPEG (8 MP, just under the 256 KB cap) from the card and as a raw body; the largest MCP requests; parallel REST and FTP transfers; a combined case (a large SNMP dataset walked + the JPEG + MCP writes at once). Prints the global PSRAM minimum after each. Reboot first for a clean minimum. |
