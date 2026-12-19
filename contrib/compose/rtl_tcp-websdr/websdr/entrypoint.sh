#!/bin/bash
# Put this file at ./websdr/entrypoint.sh and copy websdr-dist11/ and pub/
# from your PA3FWM WebSDR distribution into ./websdr/.
# The rtl-sdr container image provides the runtime libraries websdr64 needs,
# so nothing has to be installed on the old host.
cd /opt/websdr/websdr-dist11/
sleep 3
exec ./websdr64
