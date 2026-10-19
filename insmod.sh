make clean
make all -j
sudo rmmod ms91xx 2>/dev/null
sudo insmod ms91xx.ko
