#include "llama_server_shim.hpp"

int main(int argc, char** argv) {
    ciel::llama_host::LlamaServerShim shim;
    return shim.run(argc, argv);
}
