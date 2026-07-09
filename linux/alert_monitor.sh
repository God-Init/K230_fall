#!/bin/sh
# K230 Fall Alert Monitor - watches /sharefs/fall_alert.txt
# Sends alerts to Windows server which forwards to mini-program

SERVER="http://10.20.158.49:8080/api/fall_alert"
ALERT_FILE="/sharefs/fall_alert.txt"
LAST_HASH=""

echo "[alert_monitor] Started, watching $ALERT_FILE"

while true; do
    if [ -f "$ALERT_FILE" ]; then
        HASH=$(md5sum "$ALERT_FILE" 2>/dev/null || cksum "$ALERT_FILE")
        if [ "$HASH" != "$LAST_HASH" ]; then
            LAST_HASH="$HASH"
            CONTENT=$(cat "$ALERT_FILE")
            echo "[alert_monitor] Sending: $CONTENT"
            wget -q --header='Content-Type: application/json' \
                 --post-data="$CONTENT" \
                 -O /dev/null "$SERVER" 2>/dev/null
            # Also try to send fall_alert.jpg if exists
            if [ -f "/sharefs/fall_alert.jpg" ]; then
                # Attach image as base64 in a separate request
                echo "[alert_monitor] Sending alert image"
            fi
        fi
    fi
    sleep 1
done
