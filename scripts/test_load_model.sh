#!/bin/bash
# test load model files from mfs directory

set +x
# conda activate vllm-ghe

MODELDIR=/mfs/Qwen3-8B
#MODELDIR=/mnt/ramdisk/Qwen3-8B
LOGFILE="read.`date '+%m%d%H%M'`.log"

sync
echo 3 > /proc/sys/vm/drop_caches
sleep 5

startsec=$(date +%s)
echo "`date '+%Y-%m-%d %H:%M:%S'` ===load model start from ${MODELDIR}" | tee -a ${LOGFILE}

for i in `seq 1 5`
do
{
	fname=${MODELDIR}/model-0000$i-of-00005.safetensors
	echo "read $fname"
	dd if=$fname of=/dev/null bs=1M
}
done

endsec=$(date +%s)
secs=$(echo "$endsec - $startsec" | bc)
echo "`date '+%Y-%m-%d %H:%M:%S'` ===load model end($secs) from ${MODELDIR}" | tee -a ${LOGFILE}
