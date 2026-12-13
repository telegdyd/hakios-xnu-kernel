# Negroni expanded RAM

The paired loader and XNU patches reclaim 800 MiB on the 8 GiB Negroni.
They were tested against HakiOS 06dc39ae and assembled XNU 4085adfd.
The loader patch is since redone for the December 13 merge of upstream
and applies there; that pair has not been built or booted.
Apply together for a dedicated Negroni build. The patched XNU requires
the experimental boot arguments and will reject the ordinary layout.

The screen-off patch keeps cores available under load and restores the
board mask after three quiet governor samples. The original 4000 MiB
memfill test verified all ten workers in 72.4 seconds. Both additional
banks were allocated in full. Standby power remains unmeasured.
