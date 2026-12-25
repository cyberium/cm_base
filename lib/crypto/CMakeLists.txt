# SPDX-License-Identifier: MIT
find_package(OpenSSL 3 REQUIRED GLOBAL)

add_library(cm_crypto STATIC src/BigNum.cpp src/Error.cpp src/Hmac.cpp src/Random.cpp src/Sha1.cpp src/Srp6.cpp src/Totp.cpp)
add_library(cm::crypto ALIAS cm_crypto)
target_include_directories(cm_crypto PUBLIC include)
target_compile_features(cm_crypto PUBLIC cxx_std_20)
target_link_libraries(cm_crypto PUBLIC cm::bytes OpenSSL::Crypto PRIVATE cm_warnings)

cm_add_test(cm_crypto_tests SOURCES tests/CryptoTests.cpp tests/Srp6Tests.cpp tests/TotpTests.cpp LIBS cm::crypto)

cm_add_fuzzer(cm_crypto_fuzz_srp6 SOURCES fuzz/FuzzSrp6.cpp LIBS cm::crypto)
cm_add_fuzzer(cm_crypto_fuzz_base32 SOURCES fuzz/FuzzBase32.cpp LIBS cm::crypto)
