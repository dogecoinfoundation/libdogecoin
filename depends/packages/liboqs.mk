package=liboqs

# Upstream liboqs (open-quantum-safe) — Falcon-512 and Dilithium2 only.
# Raccoon-G-44 is provided by the in-tree port under src/raccoon_g (enabled via
# RACCOON_G=1 / --enable-raccoon-g) and does not require liboqs at all.
$(package)_version=0.15.0
$(package)_download_path=https://github.com/open-quantum-safe/liboqs/archive/refs/tags
$(package)_file_name=$($(package)_version).tar.gz
$(package)_sha256_hash=3983f7cd1247f37fb76a040e6fd684894d44a84cecdcfbdb90559b3216684b5c

# The ML-DSA AVX2 code in liboqs 0.12.0-0.15.0 skips the ||z|| bound check in
# verification and rounds one use_hint() case wrongly, so its result depends on
# the CPU (open-quantum-safe/liboqs#2721). Build only the portable ML-DSA code.
# liboqs 0.16.0 replaced that code, but it also removed SPHINCS+.

define $(package)_build_cmds
	mkdir -p build && cd build && \
	cmake -DOQS_BUILD_ONLY_LIB=ON -DOQS_USE_OPENSSL=OFF -DBUILD_SHARED_LIBS=OFF \
		-DOQS_ENABLE_SIG_ml_dsa_44_avx2=OFF -DOQS_ENABLE_SIG_ml_dsa_65_avx2=OFF -DOQS_ENABLE_SIG_ml_dsa_87_avx2=OFF \
		-DOQS_MINIMAL_BUILD="SIG_falcon_512;SIG_falcon_1024;SIG_ml_dsa_44;SIG_ml_dsa_65;SIG_ml_dsa_87;SIG_sphincs_shake_128s_simple;SIG_sphincs_shake_128f_simple" \
		-DCMAKE_INSTALL_PREFIX=$(host_prefix) .. && \
	$(MAKE)
endef

define $(package)_stage_cmds
	cd build && $(MAKE) DESTDIR=$($(package)_staging_dir) install
endef
