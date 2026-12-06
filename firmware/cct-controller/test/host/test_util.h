// Мини-фреймворк хост-тестов. Запускается обычным cl.exe/gcc, без ESP-IDF.

#pragma once

#include <math.h>
#include <stdio.h>
#include <string.h>

extern int g_checks;
extern int g_fails;

#define CHECK(cond)                                                                        \
    do {                                                                                   \
        ++g_checks;                                                                        \
        if (!(cond)) {                                                                     \
            ++g_fails;                                                                     \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
        }                                                                                  \
    } while (0)

#define CHECK_I(actual, expected)                                                          \
    do {                                                                                   \
        ++g_checks;                                                                        \
        const long long a_ = (long long)(actual);                                          \
        const long long e_ = (long long)(expected);                                        \
        if (a_ != e_) {                                                                    \
            ++g_fails;                                                                     \
            printf("  FAIL %s:%d: %s = %lld, expected %lld\n", __FILE__, __LINE__, #actual, \
                   a_, e_);                                                                \
        }                                                                                  \
    } while (0)

#define CHECK_NEAR(actual, expected, tol)                                                  \
    do {                                                                                   \
        ++g_checks;                                                                        \
        const double a_ = (double)(actual);                                                \
        const double e_ = (double)(expected);                                              \
        if (fabs(a_ - e_) > (double)(tol)) {                                               \
            ++g_fails;                                                                     \
            printf("  FAIL %s:%d: %s = %.4f, expected %.4f +- %.4f\n", __FILE__, __LINE__, \
                   #actual, a_, e_, (double)(tol));                                        \
        }                                                                                  \
    } while (0)

void test_proto(void);
void test_fade_logic(void);
void test_pwm_gamma(void);
void test_input(void);
void test_sim(void);
void test_params(void);
void test_prov_form(void);
void test_ip(void);
void test_json(void);
void test_led(void);
