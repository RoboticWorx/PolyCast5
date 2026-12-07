# orlp/ed25519 @ b1f19fab4aebe607805620d25a5e42566ce46a0e (https://github.com/orlp/ed25519)
# zlib license (see license.txt). Upstream files are vendored UNMODIFIED; only the
# layout differs (ed25519.h moved to include/). Not built: seed.c (OS RNG; callers seed
# from esp_fill_random), add_scalar.c and test.c, so ed25519_add_scalar() must not be called.
idf_component_register(
    SRCS
        "src/fe.c"
        "src/ge.c"
        "src/sc.c"
        "src/sha512.c"
        "src/keypair.c"
        "src/sign.c"
        "src/verify.c"
        "src/key_exchange.c"

    INCLUDE_DIRS
        "include"

    PRIV_INCLUDE_DIRS
        "src"
)

# seed.c is not built: hide ed25519_create_seed() from every includer
target_compile_definitions(${COMPONENT_LIB} PUBLIC ED25519_NO_SEED)

# Project default is -Og; -O2 cuts the ed25519_verify stack chain 3792 -> 3232 B
target_compile_options(${COMPONENT_LIB} PRIVATE -O2)
