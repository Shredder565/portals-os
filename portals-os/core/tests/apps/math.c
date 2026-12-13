#include <stdio.h>
/* Integer and floating point checks; volatile keeps the compiler from folding everything. */
int main(void) {
    volatile long long a = 123456789, b = 987654321;
    long long prod = a * b;
    long long q = prod / 1000, r = prod % 1000;
    unsigned long long fact = 1;
    for (volatile int i = 1; i <= 20; i++) fact *= i;
    volatile double x = 2.0;
    double s = x;            /* Newton's method square root of 2 */
    for (int i = 0; i < 20; i++) s = 0.5 * (s + x / s);
    double pi = 0;           /* Leibniz series */
    for (int k = 0; k < 100000; k++) pi += (k % 2 ? -4.0 : 4.0) / (2 * k + 1);
    printf("prod=%lld q=%lld r=%lld 20!=%llu\n", prod, q, r, fact);
    printf("sqrt2=%f pi=%.4f neg=%.2f hex=%x\n", s, pi, -1.5 * x, 255);
    printf("RESULT math OK %lld %llu %.6f %.3f\n", prod, fact, s, pi);
    return 0;
}
