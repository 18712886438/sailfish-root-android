CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Wl,-z,max-page-size=16384
VK_INC ?= /usr/include
VK_LIB ?= /opt/sfos-gpu/deps/lib
ANGLE_LIB ?= /opt/sfos-gpu/angle/lib

TARGETS := libangle-wayland.so libangle-egl-alias.so libangle-gles-alias.so \
           libsfoskbase.so liblipstick-shm-alpha.so sfos-gpucheck

.PHONY: all clean

all: $(TARGETS)

libangle-wayland.so: angle_wayland.c
	$(CC) $(CFLAGS) -std=c11 -fPIC -shared -pthread \
	    -Wl,-z,defs,-soname,libEGL.so.1 \
	    $< -ldl -o $@

# Thin DT_NEEDED alias so dlopen("libEGL.so") (Gecko EmbedLite) resolves via
# /etc/ld.so.cache to the exact same libangle-wayland.so (SONAME libEGL.so.1)
# already loaded by Qt5, even under AT_SECURE=1 setgid Sailfish boosters/sailjail.
libangle-egl-alias.so: libangle-wayland.so alias_stub.c
	$(CC) -shared -nostdlib -Wl,-z,max-page-size=16384 \
	    -Wl,-soname,libEGL.so -Wl,--no-as-needed \
	    alias_stub.c -L. -l:libangle-wayland.so -o $@

# Thin DT_NEEDED alias so DT_NEEDED libGLESv2.so.2 (Qt5) resolves via
# /etc/ld.so.cache to Electron ANGLE's libangle-gles.so (SONAME libGLESv2.so)
# even under AT_SECURE=1 setgid Sailfish boosters/sailjail.
libangle-gles-alias.so: alias_stub.c
	$(CC) -shared -nostdlib -Wl,-z,max-page-size=16384 \
	    -Wl,-soname,libGLESv2.so.2 -Wl,--no-as-needed \
	    alias_stub.c -L$(ANGLE_LIB) -l:libangle-gles.so -o $@

libsfoskbase.so: kbase_compat.c
	$(CC) $(CFLAGS) -U_FORTIFY_SOURCE -fPIC -shared -pthread $< -ldl -o $@

liblipstick-shm-alpha.so: lipstick_shm_alpha.c
	$(CC) $(CFLAGS) -fPIC -shared -Wl,-z,defs $< -ldl -o $@

sfos-gpucheck: gpucheck.c
	$(CC) $(CFLAGS) -std=c11 -fPIE -pie -I$(VK_INC) -L$(VK_LIB) \
	    -Wl,-rpath,/opt/sfos-gpu/deps/lib \
	    $< -l:libvulkan.so.1 -ldl -o $@

clean:
	rm -f $(TARGETS)
