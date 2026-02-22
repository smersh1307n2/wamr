// Простой wasm для wamr
__attribute__((import_module, "env"), import_name("puts"))
int puts(const char *s);

__attribute__((export_name("add")))
int add(int a, int b) {
    return a + b;
}

__attribute__((export_name("main")))
int _main() {
    puts("Hello from wasm!");
    return 0;
}
