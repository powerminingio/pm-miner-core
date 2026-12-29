# Vendored bitcoin-core/secp256k1 (v0.6.0), trimmed to the modules the Stratum V2
# Noise handshake needs: ElligatorSwift key exchange (BIP324) and BIP340 Schnorr
# signature verification for the pool's authority certificate.
#
# Upstream sources are unmodified; see COPYING for the MIT license. This tree is
# excluded from the MISRA audit (docs/MISRA_DEVIATIONS.md) because it is
# third-party code held at its upstream revision.

idf_component_register(
    SRCS
        "src/secp256k1.c"
        "src/precomputed_ecmult.c"
        "src/precomputed_ecmult_gen.c"
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "src"
        "."
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    ENABLE_MODULE_ELLSWIFT=1
    ENABLE_MODULE_EXTRAKEYS=1
    ENABLE_MODULE_SCHNORRSIG=1
    # 8 keeps the a*G+b*P table at ~8 KB. Verification happens once per pool
    # connection, so a larger window would buy nothing.
    ECMULT_WINDOW_SIZE=8
    USE_EXTERNAL_DEFAULT_CALLBACKS=1
)

# Third-party code: do not fail the build on upstream's warning style.
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-error
    -Wno-unused-function
    -Wno-unused-parameter
)
