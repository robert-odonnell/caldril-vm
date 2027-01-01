// Cross-VM grant probe. Load the TypeScript Caller built from caller.ts and the pinned
// PackageNative fixture, Prelude and Std from the working directory on either VM.
#include "caldril/caldril_native.h"
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

static bool identityMode;
static int created, counted, echoes, reads, staticCalls;
static int documents(void*, rill_native_call call) {
    ++staticCalls;
    rill_native_return(call, 42);
    return 0;
}
static int strings(void*, rill_native_call call) {
    constexpr char bytes[] = "caf\xc3\xa9" "read";
    constexpr size_t lengths[] = {5, 4};
    return rill_native_return_string_array(call, bytes, sizeof(bytes) - 1, lengths, 2);
}
static int current(void*, rill_native_call call) {
    uint64_t receiver{};
    if (rill_value_host_id(call, rill_native_arg(call, 0), &receiver) || receiver != 7)
        return rill_native_fail(call, "incorrect accessor receiver");
    ++reads;
    rill_native_return(call, 42);
    return 0;
}
static int create(void*, rill_native_call call) {
    rill_value object{};
    if (rill_new_host(call, rill_native_result_type(call), identityMode ? 7 + created : 7, &object)) return 1;
    rill_native_return(call, object);
    ++created;
    return 0;
}
static int count(void*, rill_native_call call) {
    uint64_t receiver{};
    size_t size{};
    const auto key = rill_value_string(call, rill_native_arg(call, 1), &size);
    if (rill_value_host_id(call, rill_native_arg(call, 0), &receiver) || receiver != 7 ||
        !key || size != 6 || std::memcmp(key, "answer", size))
        return rill_native_fail(call, "incorrect receiver or index key");
    ++counted;
    rill_native_return(call, 42);
    return 0;
}
// Return the exact value received. In the nested call the host receives its
// own empty options record back through TypeScript.
static int echo(void*, rill_native_call call) {
    const int expected[] = {0, 1, 2, 1, 1};
    const auto value = rill_native_arg(call, 1);
    int state = 0;
    if (!rill_value_is_null(value)) {
        rill_value field{};
        if (rill_value_field(call, value, rill_native_arg_type(call, 1), 0, &field))
            return rill_native_fail(call, "incorrect options record");
        state = rill_value_is_null(field) ? 1 : 2;
        rill_value unboxed{};
        if (state == 2 && (rill_value_unbox(call, field, &unboxed) || unboxed != 0))
            return rill_native_fail(call, "incorrect present scalar");
    }
    if (echoes >= 5 || state != expected[echoes++]) return rill_native_fail(call, "incorrect presence");
    rill_native_return(call, value);
    return 0;
}
int main(int argc, char** argv) {
    if ((rill_abi_version() >> 16) != RILL_ABI_VERSION_MAJOR) {
        std::fputs("caldril_host ABI version mismatch\n", stderr);
        return 1;
    }
    identityMode = argc > 1 && std::strcmp(argv[argc - 1], "--identity") == 0;
    if (identityMode) --argc;
    const bool stringsMode = argc > 1 && std::strcmp(argv[argc - 1], "--strings") == 0;
    if (stringsMode) --argc;
    // With explicit module paths, run the single current() call from PackageViewTests.
    const bool singleCall = argc > 1;
    const std::vector<const char*> modules = singleCall
        ? std::vector<const char*>(argv + 1, argv + argc)
        : std::vector<const char*>{"Caller.rmod", "PackageNative.rmod", "Prelude.rmod", "Std.rmod"};
    for (int grant : {0,1}) {
        if (singleCall && !grant) continue;
        const char* rights[] = {"model"};
        rill_native_method methods[] = {{"Model.get", "i:os", 1, count, nullptr}, {"Model.echo", "o:oo", 1, echo, nullptr}, {"Model.current", "i:o", 1, current, nullptr}, {"Model.documents", "i:", 1, documents, nullptr},
                                        {"Model.strings", "S:", 1, strings, nullptr}};
        rill_native_interface iface{"Model", 1, create, nullptr, methods, 5};
        rill_native_library lib{sizeof(lib), "fixture.model", 1, rights, 1, &iface, 1};
        rill_machine* machine{};
        rill_machine_options options{};
        options.struct_size = sizeof(options);
        if (rill_machine_create(&options, &machine) != RILL_OK) return 1;
        for (auto filename : modules) {
            std::ifstream input(filename, std::ios::binary);
            std::vector<unsigned char> bytes(std::istreambuf_iterator<char>(input), {});
            if (rill_machine_load_module(machine, bytes.data(), bytes.size()) != RILL_OK) return 2;
        }
        if (rill_native_register(machine, &lib) != RILL_OK || rill_native_grant(machine, lib.name, grant) != RILL_OK) return 3;
        auto bound = rill_machine_select_entry(machine, nullptr);
        if (bound != RILL_OK) {
            char message[4096]{};
            size_t len{};
            rill_machine_diagnostic(machine, message, sizeof(message), &len);
            std::puts(message);
            if (grant || !std::strstr(message, "grant fixture.model:model is not given")) return 4;
        } else {
            rill_exit_record exit{};
            exit.struct_size = sizeof(exit);
            if (rill_machine_run(machine, &exit) != RILL_OK) return 5;
            std::printf("grant %d status %u trap %u created %d counted %d echoes %d\n",grant,exit.status,exit.trap_code,created,counted,echoes);
            if (stringsMode && exit.status != RILL_EXIT_RETURNED) return 6;
            if (singleCall && !stringsMode && (exit.status != RILL_EXIT_RETURNED || created != (identityMode ? 2 : 1) || reads != 1)) return 6;
            if (!singleCall && grant && (exit.status != RILL_EXIT_RETURNED || created != 1 || counted != 1 || echoes != 5 || reads != 1 || staticCalls != 1)) return 6;
            if (!grant && (exit.status != RILL_EXIT_TRAPPED || created || counted || echoes || reads || staticCalls)) return 7;
        }
        rill_machine_destroy(machine);
    }
}
