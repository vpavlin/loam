# Host test of the storage JNI glue

`harness.c` compiles `../jni/logos_storage_ffi.c` for the desktop with a minimal fake JNIEnv and calls it
in StorageEngine's order against a host build of the same libstorage (see ../PROVENANCE):

    gcc -DJNI_CLASS_PREFIX=Java_xyz_vpavlin_loam_storage_StorageNative_ -I$JAVA_HOME/include -I$JAVA_HOME/include/linux \
      -I../jni -I../jni/generated harness.c ../jni/logos_storage_ffi.c ../jni/tinycbor/cbor*.c \
      -L<host libstorage dir> -lstorage -lpthread -Wl,-rpath,<host libstorage dir> -o harness
    ./harness cfg.json <cid> <peerId> <multiaddr> [download-path]      # cfg.json: data-dir + bootstrap-node SPRs

2026-12-04 (v0.6.0 port): the newest Backpack index found through the DHT alone in 5-11 s, downloaded
in full (38,753 B), exists/cancel/disconnect_all OK. Known upstream race: storage_stop within a few
seconds of disconnect_all aborts (libp2p address_manager.verifyEach, "dispatcher is nil"); Loam never
stops a running node, so it can't hit it. NO_DISCONNECT=1 / WAIT_AFTER=<s> isolate it.
