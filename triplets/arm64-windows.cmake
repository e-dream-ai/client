# vcpkg's own arm64-windows triplet, plus one setting. Found through "overlay-triplets" in
# vcpkg-configuration.json, so the usual --triplet arm64-windows gets it.
set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE dynamic)

# OpenSSL must not read openssl.cnf by itself (#1007). vcpkg builds it with its own package
# folder on the build machine as OPENSSLDIR, so the libcrypto we ship would look for a
# configuration file, which can name a library to load, at a path on the user's machine
# that nothing protects. The client uses no OpenSSL configuration file.
set(OPENSSL_NO_AUTOLOAD_CONFIG ON)
