// SPDX-License-Identifier: GPL-2.0-or-later
//
// Freestanding runtime: the memory/string functions the compiler may call,
// and a small printf.  Built with -fno-builtin so these loops stay loops.
#include "kernel.h"

extern "C" void* memcpy(void* d, const void* s, size_t n) {
    void* ret = d;
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n)::"memory");
    return ret;
}

extern "C" void* memset(void* d, int c, size_t n) {
    void* ret = d;
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
    return ret;
}

extern "C" void* memmove(void* d, const void* s, size_t n) {
    auto* dp = static_cast<unsigned char*>(d);
    auto* sp = static_cast<const unsigned char*>(s);
    if (dp <= sp || dp >= sp + n) return memcpy(d, s, n);
    while (n--) dp[n] = sp[n];
    return d;
}

extern "C" int memcmp(const void* a, const void* b, size_t n) {
    auto* x = static_cast<const unsigned char*>(a);
    auto* y = static_cast<const unsigned char*>(b);
    for (size_t i = 0; i < n; ++i)
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return 0;
}

extern "C" size_t strlen(const char* s) {
    size_t n = 0;
    while (s[n]) ++n;
    return n;
}

// ---- 64-bit division ----------------------------------------------------------
// clang's MSVC target calls _alldiv/_aulldiv/_allrem/_aullrem for 64-bit
// division; divide.S has those entry points and calls this.  mode bit 0:
// signed operands; bit 1: return the remainder instead of the quotient.  As
// with the CPU's DIV, a zero divisor raises #DE.

extern "C" ULONGLONG XKCDECL xk_divmod64(ULONGLONG n, ULONGLONG d, ULONG mode) {
    bool neg_q = false, neg_r = false;
    if (mode & 1) {
        if ((LONGLONG)n < 0) { n = 0 - n; neg_q = !neg_q; neg_r = true; }
        if ((LONGLONG)d < 0) { d = 0 - d; neg_q = !neg_q; }
    }
    if (d == 0) __asm__ volatile("xorl %%ecx, %%ecx\n\tdivl %%ecx" ::: "eax", "ecx", "edx");
    ULONGLONG q = 0, r = 0;
    if ((n >> 32) == 0 && (d >> 32) == 0) {   // both fit in 32 bits: one DIV
        q = (ULONG)n / (ULONG)d;
        r = (ULONG)n % (ULONG)d;
    } else {                                   // shift and subtract
        for (int i = 63; i >= 0; --i) {
            ULONGLONG carry = r >> 63;   // r << 1 would overflow: r > d then
            r = (r << 1) | ((n >> i) & 1);
            if (carry || r >= d) { r -= d; q |= 1ULL << i; }
        }
    }
    if (mode & 2) return neg_r ? 0 - r : r;
    return neg_q ? 0 - q : q;
}

// ---- printf -----------------------------------------------------------------
// %[-][0][width][l|ll|h]{d,i,u,x,X,p,s,c,%}.  No floating point.

namespace {

struct Out {
    char* buf;
    size_t limit;   // characters that may be stored
    size_t pos;
    void put(char c) {
        if (pos < limit) buf[pos] = c;
        ++pos;
    }
};

void put_number(Out& o, ULONGLONG v, unsigned base, bool upper, bool neg, int width, bool zero, bool left) {
    char tmp[24];
    int n = 0;
    const char* digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    do {
        // Base 10 or 16 only, so no 64-bit division helper is needed.
        unsigned d;
        if (base == 16) {
            d = (unsigned)(v & 15);
            v >>= 4;
        } else {
            // v / 10 by long division on 32-bit halves.
            ULONG hi = (ULONG)(v >> 32), lo = (ULONG)v;
            ULONG qhi = hi / 10, r = hi % 10;
            ULONGLONG rest = ((ULONGLONG)r << 32) | lo;
            // rest < 10 * 2^32: divide in two 32-bit steps.
            ULONG mid = (ULONG)(rest >> 16);
            ULONG qmid = mid / 10;
            ULONG r2 = mid % 10;
            ULONG low = (r2 << 16) | (lo & 0xFFFF);
            ULONG qlow = low / 10;
            d = low % 10;
            v = ((ULONGLONG)qhi << 32) | ((ULONGLONG)qmid << 16) | qlow;
        }
        tmp[n++] = digits[d];
    } while (v);
    int len = n + (neg ? 1 : 0);
    if (!left && !zero)
        for (; len < width; ++len) o.put(' ');
    if (neg) o.put('-');
    if (!left && zero)
        for (; len < width; ++len) o.put('0');
    while (n) o.put(tmp[--n]);
    if (left)
        for (; len < width; ++len) o.put(' ');
}

void format(Out& o, const char* fmt, va_list ap) {
    for (const char* p = fmt; *p; ++p) {
        if (*p != '%') {
            o.put(*p);
            continue;
        }
        ++p;
        bool left = false, zero = false;
        for (;; ++p) {
            if (*p == '-') left = true;
            else if (*p == '0') zero = true;
            else break;
        }
        int width = 0;
        if (*p == '*') {
            width = va_arg(ap, int);
            ++p;
        } else {
            while (*p >= '0' && *p <= '9') width = width * 10 + (*p++ - '0');
        }
        int lng = 0;
        while (*p == 'l') { ++lng; ++p; }
        while (*p == 'h') ++p;
        switch (*p) {
        case 'd':
        case 'i': {
            LONGLONG v = lng >= 2 ? va_arg(ap, LONGLONG) : va_arg(ap, LONG);
            bool neg = v < 0;
            put_number(o, neg ? (ULONGLONG)(-v) : (ULONGLONG)v, 10, false, neg, width, zero, left);
            break;
        }
        case 'u':
        case 'x':
        case 'X': {
            ULONGLONG v = lng >= 2 ? va_arg(ap, ULONGLONG) : va_arg(ap, ULONG);
            put_number(o, v, *p == 'u' ? 10 : 16, *p == 'X', false, width, zero, left);
            break;
        }
        case 'p':
            put_number(o, (ULONG)va_arg(ap, void*), 16, false, false, 8, true, false);
            break;
        case 's': {
            const char* s = va_arg(ap, const char*);
            if (!s) s = "(null)";
            int len = (int)strlen(s);
            if (!left)
                for (; len < width; ++len) o.put(' ');
            while (*s) o.put(*s++);
            if (left)
                for (; len < width; ++len) o.put(' ');
            break;
        }
        case 'c':
            o.put((char)va_arg(ap, int));
            break;
        case '%':
            o.put('%');
            break;
        case 0:
            --p;
            break;
        default:
            o.put('%');
            o.put(*p);
            break;
        }
    }
}

}  // namespace

int xk_vsnprintf(char* buf, size_t size, const char* fmt, va_list ap) {
    Out o{buf, size ? size - 1 : 0, 0};
    format(o, fmt, ap);
    if (size) buf[o.pos < size ? o.pos : size - 1] = 0;
    return (int)o.pos;
}

// The kernel's RtlSnprintf family: a result that does not fit fills the buffer
// without a terminator and returns -1 (the Complex 4627 kernel, kernel test suite).
int xk_vsnprintf_truncating(char* buf, size_t size, const char* fmt, va_list ap) {
    Out o{buf, size, 0};
    format(o, fmt, ap);
    if (o.pos < size) buf[o.pos] = 0;
    return o.pos <= size ? (int)o.pos : -1;
}

int xk_snprintf(char* buf, size_t size, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = xk_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

extern "C" char* strncpy(char* d, const char* s, size_t n) {
    size_t i = 0;
    for (; i < n && s[i]; ++i) d[i] = s[i];
    for (; i < n; ++i) d[i] = 0;
    return d;
}

extern "C" int strncmp(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) return (unsigned char)a[i] < (unsigned char)b[i] ? -1 : 1;
        if (!a[i]) return 0;
    }
    return 0;
}

extern "C" int strcmp(const char* a, const char* b) {
    while (*a && *a == *b) ++a, ++b;
    return (unsigned char)*a - (unsigned char)*b;
}
