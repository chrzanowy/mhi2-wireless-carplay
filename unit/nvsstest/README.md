# wlcp_nvsstest: H.264 on the CarPlay video layer without dio_manager (car experiment, receiver plan B)

Plays an Annex B H.264 clip through the unit's own NVIDIA libraries (libKD.so, libnvss_video.so, loaded at run time) on layer 59,
then hides the layer and closes. Every call result is printed; the program stops at the first failure and refuses when the decoder
is busy (wired CarPlay running). Without `-d` nothing outside the decoder is touched; `-d CTX` also switches the display context
(`dmdt dc 95 59`, `dmdt sc 0 95`) and restores `dmdt sc 0 CTX` at the end.

The call order and structure fields are protocol facts from a behaviour report on a working implementation
(private research notes); they are not verified on MU1161.

    wlcp_nvsstest [-x X -y Y -w W -h H] [-f FPS] [-l LOOPS] [-o OUTDEV] [-L LAYER] [-d CTX] FILE.h264
    bash test/run_test.sh          # host test against a recording stand-in of the two libraries (needs ffmpeg)

QNX build (docker image qnx65-armv7-toolchain:8.5): `arm-unknown-nto-qnx6.5.0eabi-gcc -O2 -std=gnu99 -Wall -Wextra -Werror`.
Test clip: `ffmpeg -f lavfi -i testsrc=size=800x480:rate=30 -t 5 -c:v libx264 -profile:v baseline -bf 0 -g 30 -pix_fmt yuv420p -f h264 clip.h264`.
