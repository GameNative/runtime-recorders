// The few C runtime functions the recorder needs, so the DLL imports nothing but KERNEL32.
// Built with -fno-builtin -fno-tree-loop-distribute-patterns so these loops stay loops.
#include <stddef.h>

extern "C" {
void *memcpy(void *d, const void *s, size_t n) {
    unsigned char *dp = (unsigned char *)d;
    const unsigned char *sp = (const unsigned char *)s;
    while (n--) *dp++ = *sp++;
    return d;
}
void *memmove(void *d, const void *s, size_t n) {
    unsigned char *dp = (unsigned char *)d;
    const unsigned char *sp = (const unsigned char *)s;
    if (dp < sp) { while (n--) *dp++ = *sp++; }
    else { dp += n; sp += n; while (n--) *--dp = *--sp; }
    return d;
}
void *memset(void *d, int c, size_t n) {
    unsigned char *dp = (unsigned char *)d;
    while (n--) *dp++ = (unsigned char)c;
    return d;
}
int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    for (; n--; x++, y++) if (*x != *y) return *x < *y ? -1 : 1;
    return 0;
}
size_t strlen(const char *s) {
    const char *p = s;
    while (*p) p++;
    return (size_t)(p - s);
}
// Heap sort: O(n log n), no recursion, no allocation.
void qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *)) {
    unsigned char *b = (unsigned char *)base;
    auto swap = [&](size_t i, size_t j) {
        unsigned char *x = b + i * size, *y = b + j * size;
        for (size_t k = 0; k < size; k++) { unsigned char t = x[k]; x[k] = y[k]; y[k] = t; }
    };
    auto sift = [&](size_t root, size_t end) {
        for (;;) {
            size_t child = 2 * root + 1;
            if (child >= end) return;
            if (child + 1 < end && cmp(b + child * size, b + (child + 1) * size) < 0) child++;
            if (cmp(b + root * size, b + child * size) >= 0) return;
            swap(root, child);
            root = child;
        }
    };
    if (n < 2) return;
    for (size_t i = n / 2; i-- > 0;) sift(i, n);
    for (size_t end = n - 1; end > 0; end--) { swap(0, end); sift(0, end); }
}
}
