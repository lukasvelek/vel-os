#include <stddef.h>
#include "core/seccomp.h"
#include "lib/string.h"

// classic BPF's instruction codes, those Linux lets a seccomp filter use
enum {
    LD_ABS = 0x20, LD_LEN = 0x80, LDX_LEN = 0x81, LD_IMM = 0x00, LDX_IMM = 0x01, LD_MEM = 0x60, LDX_MEM = 0x61, ST = 0x02, STX = 0x03,
    ADD = 0x04, SUB = 0x14, MUL = 0x24, DIV = 0x34, OR = 0x44, AND = 0x54, LSH = 0x64, RSH = 0x74, NEG = 0x84, XOR = 0xA4,
    JA = 0x05, JEQ = 0x15, JGT = 0x25, JGE = 0x35, JSET = 0x45,
    X = 0x08, // the operand is X, not k
    RET_K = 0x06, RET_A = 0x16, TAX = 0x07, TXA = 0x87,
};
#define MEM_WORDS 16

// Every jump goes forward and stays inside, and the last instruction returns: so a filter always ends, inside itself.
bool bpf_valid(const struct bpf_insn *p, uint32_t n)
{
    if (n == 0 || n > BPF_MAX)
        return false;
    for (uint32_t i = 0; i < n; i++)
    {
        uint32_t k = p[i].k, left = n - i - 1; // instructions after this one
        switch (p[i].code)
        {
            case LD_ABS:
                if (k % 4 != 0 || k >= sizeof(struct seccomp_data))
                    return false;
                break;
            case LD_MEM: case LDX_MEM: case ST: case STX:
                if (k >= MEM_WORDS)
                    return false;
                break;
            case DIV:
                if (k == 0)
                    return false;
                break;
            case LSH: case RSH:
                if (k >= 32)
                    return false;
                break;
            case JA:
                if (k >= left)
                    return false;
                break;
            case JEQ: case JGT: case JGE: case JSET: case JEQ | X: case JGT | X: case JGE | X: case JSET | X:
                if (p[i].jt >= left || p[i].jf >= left)
                    return false;
                break;
            case LD_LEN: case LDX_LEN: case LD_IMM: case LDX_IMM: case RET_K: case RET_A: case TAX: case TXA: case NEG:
            case ADD: case SUB: case MUL: case OR: case AND: case XOR:
            case ADD | X: case SUB | X: case MUL | X: case DIV | X: case OR | X: case AND | X: case LSH | X: case RSH | X: case XOR | X:
                break;
            default:
                return false;
        }
    }
    return p[n - 1].code == RET_K || p[n - 1].code == RET_A;
}

uint32_t bpf_run(const struct bpf_insn *p, const struct seccomp_data *d)
{
    uint32_t a = 0, x = 0, mem[MEM_WORDS] = { 0 }; // Linux refuses a filter that reads a word it never wrote; here that is 0
    for (;; p++)
    {
        uint32_t v = p->code & X ? x : p->k; // means something for arithmetic and jumps only
        switch (p->code)
        {
            case LD_ABS:  memcpy(&a, (const uint8_t *)d + p->k, 4); break;
            case LD_LEN:  a = sizeof(*d); break;
            case LDX_LEN: x = sizeof(*d); break;
            case LD_IMM:  a = p->k; break;
            case LDX_IMM: x = p->k; break;
            case LD_MEM:  a = mem[p->k]; break;
            case LDX_MEM: x = mem[p->k]; break;
            case ST:      mem[p->k] = a; break;
            case STX:     mem[p->k] = x; break;
            case TAX:     x = a; break;
            case TXA:     a = x; break;
            case NEG:     a = -a; break;
            case ADD: case ADD | X: a += v; break;
            case SUB: case SUB | X: a -= v; break;
            case MUL: case MUL | X: a *= v; break;
            case OR:  case OR | X:  a |= v; break;
            case AND: case AND | X: a &= v; break;
            case XOR: case XOR | X: a ^= v; break;
            case LSH: case LSH | X: a <<= v & 31; break;
            case RSH: case RSH | X: a >>= v & 31; break;
            case DIV: case DIV | X:
                if (v == 0)
                    return SECCOMP_KILL_THREAD; // as on Linux
                a /= v;
                break;
            case JA:      p += p->k; break;
            case JEQ: case JEQ | X:   p += a == v ? p->jt : p->jf; break;
            case JGT: case JGT | X:   p += a > v ? p->jt : p->jf; break;
            case JGE: case JGE | X:   p += a >= v ? p->jt : p->jf; break;
            case JSET: case JSET | X: p += a & v ? p->jt : p->jf; break;
            case RET_K:   return p->k;
            case RET_A:   return a;
            default:      return SECCOMP_KILL_PROCESS;
        }
    }
}
