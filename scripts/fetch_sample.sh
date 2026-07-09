#!/bin/sh
# Fetch + verify + decompress one NASDAQ TotalView-ITCH 5.0 sample day (~3.4GB
# gz -> ~12GB raw). Full listing: https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/
set -e
DAY="${1:-07302019}"
cd "$(dirname "$0")/../data"
curl -O "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/${DAY}.NASDAQ_ITCH50.gz"
curl -O "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/${DAY}.NASDAQ_ITCH50.gz.md5sum"
md5 -q "${DAY}.NASDAQ_ITCH50.gz"
cat "${DAY}.NASDAQ_ITCH50.gz.md5sum"
gunzip -kf "${DAY}.NASDAQ_ITCH50.gz"
