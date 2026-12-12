// SPDX-License-Identifier: MIT
// Thin standalone executable launcher for Slim OpenFalcon Host (`libfalcon.so`).

extern "C" int falcon_entry(int argc, char **argv);

int main(int argc, char **argv) {
    return falcon_entry(argc, argv);
}
