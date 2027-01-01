#include "parity_cases.hpp"

#include <array>
#include <cstdio>

// This function is also the raw PE32 input to the static lifter test.
extern "C" __declspec(dllexport) __declspec(naked) void __cdecl lifter_reference_step() {
    __asm {
        push ebp
        mov ebp, esp
        mov eax, [ebp + 8]
        mov edx, [ebp + 12]
        xor eax, edx
        jz zero_mixed
        call scale
        jmp add_bias
    zero_mixed:
        xor ecx, ecx
    add_bias:
        add eax, 09e3779b9h
        rol eax, 7
        cmp eax, edx
        pop ebp
        ret
    scale:
        mov ecx, eax
        shl ecx, 5
        lea eax, [eax + ecx]
        ret
    }
}

// The naked wrapper reads value, salt, and the result pointer from their cdecl stack slots.
extern "C" __declspec(naked) void __cdecl capture_lift_state(std::uint32_t, std::uint32_t, std::uint32_t*) {
    __asm {
        pushfd
        pushad
        push dword ptr [esp + 44]
        push dword ptr [esp + 44]

        mov eax, 010203040h
        mov ecx, 011223344h
        mov edx, 022334455h
        mov ebx, 033445566h
        mov ebp, 055667788h
        mov esi, 066778899h
        mov edi, 0778899aah
        push 0202h
        popfd
        call lifter_reference_step

        pushfd
        pushad
        mov edi, [esp + 92]
        mov eax, [esp + 28]
        mov [edi], eax
        mov eax, [esp + 24]
        mov [edi + 4], eax
        mov eax, [esp + 20]
        mov [edi + 8], eax
        mov eax, [esp + 16]
        mov [edi + 12], eax

        // First pushad saved the wrapper ESP minus 4; the guest entered at wrapper ESP minus 48.
        // Second pushad saved ESP after pushfd, so the guest returned with that saved ESP plus 4.
        mov eax, [esp + 12]
        sub eax, [esp + 56]
        add eax, 48
        mov [edi + 16], eax
        mov eax, [esp + 8]
        mov [edi + 20], eax
        mov eax, [esp + 4]
        mov [edi + 24], eax
        mov eax, [esp]
        mov [edi + 28], eax

        mov eax, [esp + 32]
        mov [edi + 32], eax
        add esp, 44
        popad
        popfd
        ret
    }
}

int main() {
    const bool success = for_each_parity_case([](std::uint32_t value, std::uint32_t salt) {
        std::array<std::uint32_t, 9> state{};
        capture_lift_state(value, salt, state.data());
        for (std::size_t i = 0; i < state.size(); ++i) {
            const auto separator = i + 1 == state.size() ? '\n' : ' ';
            if (std::printf("%08lX%c", static_cast<unsigned long>(state[i]), separator) != 9) {
                return false;
            }
        }
        return true;
    });
    return success && std::fflush(stdout) != EOF ? 0 : 1;
}
