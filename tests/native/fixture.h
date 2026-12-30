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
typedef struct packed_record packed;
typedef int (*comparator)(const void* a, const void* b);

// The reader's layouts against the compiler's: <TAG>_SIZE, <TAG>_ALIGN and
// <TAG>_AT_<field>.
#define FIELD(record, field) record##_AT_##field = offsetof(record, field)
#define LAYOUT(record) \
  record##_SIZE = sizeof(record), record##_ALIGN = _Alignof(record)
typedef struct mixed {
  char a;
  long long b;
  short c;
  double d;
  long e;
  const char* f;
  bool g[3];
  point h[2];
  packed i;
  struct mixed* next;
  comparator j;
  struct {
    char k;
    union {
      short l;
      double m;
    };
  };
  int n[];
} mixed;
enum {
  LAYOUT(mixed),
  FIELD(mixed, a),
  FIELD(mixed, b),
  FIELD(mixed, c),
  FIELD(mixed, d),
  FIELD(mixed, e),
  FIELD(mixed, f),
  FIELD(mixed, g),
  FIELD(mixed, h),
  FIELD(mixed, i),
  FIELD(mixed, next),
  FIELD(mixed, j),
  FIELD(mixed, k),
  FIELD(mixed, l),
  FIELD(mixed, m),
  FIELD(mixed, n)
};
typedef union {
  char a[5];
  long long b;
} either;
enum { LAYOUT(either), FIELD(either, a), FIELD(either, b) };
typedef struct {
  char a;
  int b __attribute__((aligned(16)));
  either c;
} aligned;
enum {
  LAYOUT(aligned),
  FIELD(aligned, a),
  FIELD(aligned, b),
  FIELD(aligned, c)
};
typedef struct {
  int a : 3;
  unsigned b : 13;
  int : 0;
  int64_t c : 40;
  bool d : 1;
  unsigned char e;
} bits;
enum { LAYOUT(bits), FIELD(bits, e) };
// Each leads to the other.
struct second;
struct first {
  struct second* other;
  void (*visit)(struct first self);
};
struct second {
  struct first inside;
};
// Reading `some` completes struct first before `after` is read.
struct third {
  struct first some[2];
  point after;
};

enum color { RED, GREEN = 5, BLUE };
enum wide { WIDE_LOW = -1, WIDE_HIGH = 0x7fffffff };
enum unsigned_wide { UNSIGNED_WIDE = 0xffffffffffffffffULL };
enum { UNNAMED_CONSTANT = 42 };

#define FIXTURE_VERSION "1.2.3"
#define FIXTURE_NEGATIVE (-7)
#define FIXTURE_BIG 0xffffffffffffffffULL
#define FIXTURE_FLOAT 1.5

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
extern struct second pair;

#endif  // FIXTURE_H_
