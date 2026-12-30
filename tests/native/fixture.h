// The declarations behind tests/native/fixture-<abi>.bin. See
// tests/native/regenerate.sh.
#ifndef FIXTURE_H_
#define FIXTURE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct opaque opaque;
typedef struct {
  int x;
  double y;
} point;
struct __attribute__((packed)) packed_record {
  char tag;
  int64_t value;
};

enum color { RED, GREEN = 5, BLUE };
enum wide { WIDE_LOW = -1, WIDE_HIGH = 0x7fffffff };
enum unsigned_wide { UNSIGNED_WIDE = 0xffffffffffffffffULL };
enum { UNNAMED_CONSTANT = 42 };

#define FIXTURE_VERSION "1.2.3"
#define FIXTURE_NEGATIVE (-7)
#define FIXTURE_BIG 0xffffffffffffffffULL
#define FIXTURE_FLOAT 1.5

typedef int (*comparator)(const void* a, const void* b);

void no_arguments(void);
bool all_integers(bool a, signed char b, unsigned char c, short d,
                  unsigned short e, int f, unsigned g, long h, unsigned long i,
                  long long j, unsigned long long k);
double floating(float a, double b);
const char* text(const char* in, char** out, const unsigned char* bytes);
void* pointers(void* a, opaque* b, opaque** c, point* d, const int* e);
void callbacks(comparator a, void (*b)(void), void (*c)(comparator nested));
int arrays(int a[4], int b[], const char* const c[]);
point by_value(point a);
int record_argument(point a, int after);
void nameless(struct {
  int a;
  float b;
} * record);
size_t sizes(size_t a, ptrdiff_t b, int8_t c, uint64_t d);
int late(int a) __attribute__((availability(android, introduced = 26)));

extern int counter;
extern const char* const greeting;
extern const int primes[5];
extern point origin;

#endif  // FIXTURE_H_
