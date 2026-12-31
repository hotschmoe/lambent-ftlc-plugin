// Negative test: FTLC must point directly at bad_import.lmb:3:17.
__import("bad_import.lmb");

int main() {
    return static_cast<int>(lambent::bad_import::broken_kernel(1.0f));
}
