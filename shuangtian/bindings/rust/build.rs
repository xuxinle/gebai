fn main() {
    // 导入库（st_c.dll 的 MinGW 导入库）
    println!("cargo:rustc-link-search=native=D:/code/gebai-pro/shuangtian/build/dev/bin");
    println!("cargo:rustc-link-lib=dylib=st_c");
}
