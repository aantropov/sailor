vcpkg_download_distfile(archive
    URLS "https://registry.npmjs.org/naga-wasm/-/naga-wasm-${VERSION}.tgz"
    FILENAME "naga-wasm-${VERSION}.tgz"
    SHA512 41cdd2bd7677e284556692edb7d53d0fe21094e3e9b4b47f708d3bd433f36cbe353e01332a48fb358669abd9b0ed91377b4e451ce5964656d980a22fdf59e02d
)
vcpkg_extract_source_archive(source ARCHIVE "${archive}")
file(INSTALL "${source}/dist" "${source}/package.json" DESTINATION "${CURRENT_PACKAGES_DIR}/tools/${PORT}")
vcpkg_install_copyright(FILE_LIST "${source}/LICENSE-MIT" "${source}/LICENSE-APACHE")
set(VCPKG_POLICY_EMPTY_INCLUDE_FOLDER enabled)
