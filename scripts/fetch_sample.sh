#!/bin/sh
# Fetch + verify + decompress one NASDAQ TotalView-ITCH 5.0 sample day (~3.4GB
# gz -> 8.1GB raw). Full listing: https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/
set -e
DAY="${1:-07302019}"
cd "$(dirname "$0")/.."
mkdir -p data
cd data
curl -O "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/${DAY}.NASDAQ_ITCH50.gz"
curl -O "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/${DAY}.NASDAQ_ITCH50.gz.md5sum"
if command -v md5 > /dev/null; then md5 -q "${DAY}.NASDAQ_ITCH50.gz"; else md5sum "${DAY}.NASDAQ_ITCH50.gz"; fi
cat "${DAY}.NASDAQ_ITCH50.gz.md5sum"
gunzip -kf "${DAY}.NASDAQ_ITCH50.gz"
