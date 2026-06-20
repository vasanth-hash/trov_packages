cmd_/data/trov_ws/src/CH341SER/ch34x.mod := printf '%s\n'   ch34x.o | awk '!x[$$0]++ { print("/data/trov_ws/src/CH341SER/"$$0) }' > /data/trov_ws/src/CH341SER/ch34x.mod
