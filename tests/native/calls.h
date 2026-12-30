// A C library for testing the call core with calls.js, which runs on the host
// and in a runtime's test app. calls-<abi>.bin is its metadata; see
// regenerate.sh.
#ifndef CALLS_H_
#define CALLS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct handle handle;
typedef struct {
  int x;
  double y;
} point;

enum color { RED, GREEN = 5, BLUE, LAST = BLUE };
#define CALLS_VERSION "1.2.3"
#define CALLS_BIG 0xffffffffffffffffULL
#define CALLS_FLAG 0x80

bool echo_bool(bool value);
int8_t echo_int8(int8_t value);
uint8_t echo_uint8(uint8_t value);
int16_t echo_int16(int16_t value);
uint16_t echo_uint16(uint16_t value);
int32_t echo_int32(int32_t value);
uint32_t echo_uint32(uint32_t value);
int64_t echo_int64(int64_t value);
uint64_t echo_uint64(uint64_t value);
long echo_long(long value);
unsigned long echo_ulong(unsigned long value);
float echo_float(float value);
double echo_double(double value);
enum color echo_color(enum color value);

// More arguments than registers, of alternating classes and widths.
double weigh(int8_t a, double b, int64_t c, float d, uint16_t e, double f,
             int32_t g, float h, uint8_t i, int64_t j, double k, int16_t l,
             float m, uint64_t n, double o, bool p, int32_t q, double r);

size_t string_length(const char* text);
int first_byte(const char* text);
bool are_equal(const char* left, const char* right);
const char* greet(const char* name);
const char* no_string(void);

void* echo_pointer(void* pointer);
void fill(void* memory, int byte, size_t size);
int sum(const int* values, size_t count);
int sum_four(const int values[4]);
void store_int(int* out);
void store_double(double* out);
void store_string(const char** out);
int string_through(const char* const* text);

int open_handle(const char* name, handle** out);
const char* handle_name(handle* value);
int close_handle(handle* value);

const point* origin(void);
double point_y(const point* value);
point by_value(point value);

typedef int (*operation)(int left, int right);
int apply(operation op, int left, int right);
operation adder(void);
bool are_same_function(operation left, operation right);
int apply_twice(operation first, operation second, int value);
void each(const int* values, size_t count,
          void (*visit)(int value, void* context), void* context);
size_t returned_length(const char* (*name)(int index), int index);
size_t first_returned_length(const char* (*first)(int index),
                             const char* (*second)(int index),
                             void (*meanwhile)(void));
int8_t call_int8(int8_t (*function)(uint8_t value), uint8_t value);
float call_float(float (*function)(float value), float value);
bool call_bool(bool (*function)(bool value), bool value);
typedef int (*int_function)(int value);
typedef double (*double_function)(double value);
int visit_int_function(int (*visit)(const int_function* function));
int visit_double_function(int (*visit)(const double_function* function));
int64_t call_int64(int64_t (*function)(uint64_t value), uint64_t value);

void set_listener(void (*listener)(int event, const char* name));
void fire(int event);
void fire_on_thread(int event);
int apply_on_thread(operation op, int left, int right);

extern int counter;
int bump_counter(void);
extern const int primes[5];
extern int grid[2][3];
extern const char* label;
extern operation current_operation;

// Structs of every way to be passed by value. Each gets the functions of SHAPE.
typedef struct {
  uint8_t v[1];
} bytes_1;
typedef struct {
  uint8_t v[2];
} bytes_2;
typedef struct {
  uint8_t v[3];
} bytes_3;
typedef struct {
  uint8_t v[4];
} bytes_4;
typedef struct {
  uint8_t v[5];
} bytes_5;
typedef struct {
  uint8_t v[7];
} bytes_7;
typedef struct {
  uint8_t v[8];
} bytes_8;
typedef struct {
  uint8_t v[9];
} bytes_9;
typedef struct {
  uint8_t v[12];
} bytes_12;
typedef struct {
  uint8_t v[15];
} bytes_15;
typedef struct {
  uint8_t v[16];
} bytes_16;
typedef struct {
  uint8_t v[17];
} bytes_17;
typedef struct {
  uint8_t v[40];
} bytes_40;
typedef struct {
  int32_t a, b, c;
} ints_3;
typedef struct {
  int64_t a;
} long_1;
typedef struct {
  int64_t a, b;
} longs_2;
typedef struct {
  float a;
} float_1;
typedef struct {
  float a, b;
} floats_2;
// Not a struct of floats alone to arm64's ABI.
typedef struct {
  float a;
  int none[0];
} float_and_none;
// One of floats alone: a struct with nothing in it does not count. In C++ it
// has a size.
typedef struct {
  float a;
#ifndef __cplusplus
  struct {
    int none[0];
  } empty;
  struct {
    int hidden[0];
  };
#endif
} float_and_empty;
typedef struct {
  float a, b, c;
} floats_3;
typedef struct {
  float v[4];
} floats_4;
typedef struct {
  float v[5];
} floats_5;
typedef struct {
  double a;
} double_1;
typedef struct {
  double a, b;
} doubles_2;
typedef struct {
  double v[4];
} doubles_4;
typedef struct {
  floats_2 from, to;
} nested_floats;
typedef struct {
  float a;
  int b;
} float_int;
typedef struct {
  float a, b;
  double c;
} floats_double;
typedef struct {
  double a;
  int64_t b;
} double_long;
typedef struct {
  int64_t a;
  float b;
} long_float;
typedef struct {
  point a;
  uint16_t b;
} nested_point;
typedef union {
  int32_t i;
  float f;
} number;
typedef union {
  float a;
  float v[2];
} float_union;
typedef union {
  int64_t i;
  double d;
} wide_number;
typedef union {
  point p;
  int32_t i;
} point_union;
typedef struct {
  uint8_t tag;
  double value;
} __attribute__((packed)) packed_double;
typedef struct {
  uint8_t a;
  uint32_t b;
  float c;
} __attribute__((packed)) packed_ints;
typedef struct {
  unsigned a : 3;
  int b : 5;
  unsigned c : 20;
  bool d : 1;
  uint64_t e : 40;
} flags;
typedef struct {
  int kind;
  union {
    int i;
    double d;
  };
} variant;
typedef struct {
  const char* name;
  void* data;
} pointers;

typedef struct {
  int8_t a;
  double b;
  int64_t c;
} sentinels;

// clang-format off
#define EACH_SHAPE(SHAPE) \
  SHAPE(bytes_1) SHAPE(bytes_2) SHAPE(bytes_3) SHAPE(bytes_4) SHAPE(bytes_5) \
  SHAPE(bytes_7) SHAPE(bytes_8) SHAPE(bytes_9) SHAPE(bytes_12) \
  SHAPE(bytes_15) SHAPE(bytes_16) SHAPE(bytes_17) SHAPE(bytes_40) \
  SHAPE(ints_3) SHAPE(long_1) SHAPE(longs_2) SHAPE(float_1) SHAPE(floats_2) \
  SHAPE(float_and_none) SHAPE(float_and_empty) SHAPE(floats_3) \
  SHAPE(floats_4) SHAPE(floats_5) SHAPE(double_1) \
  SHAPE(doubles_2) SHAPE(doubles_4) SHAPE(nested_floats) SHAPE(float_int) \
  SHAPE(floats_double) SHAPE(double_long) SHAPE(long_float) \
  SHAPE(nested_point) SHAPE(number) SHAPE(float_union) SHAPE(wide_number) \
  SHAPE(packed_double) SHAPE(packed_ints) SHAPE(flags) SHAPE(variant) \
  SHAPE(pointers) SHAPE(point)
// clang-format on

// pick: between other arguments. late: when some registers are left and not
// enough for all three. call: through a function pointer.
#define SHAPE(type)                                                            \
  enum { SIZE_##type = sizeof(type) };                                         \
  type pick_##type(int8_t a, type first, double b, type second, int64_t c,     \
                   int which, sentinels* seen);                                \
  type late_##type(int64_t i1, int64_t i2, int64_t i3, int64_t i4, int64_t i5, \
                   double d1, double d2, double d3, double d4, double d5,      \
                   double d6, type first, type second, type third, int8_t a,   \
                   double b, int64_t c, int which, sentinels* seen);           \
  type call_##type(type (*function)(int8_t a, type first, double b,            \
                                    type second, int64_t c),                   \
                   type first, type second);
EACH_SHAPE(SHAPE)
#undef SHAPE

typedef struct person {
  const char* name;
  int age;
  struct person* next;
  operation combine;
  const int* scores;
  double weights[3];
  point places[2];
} person;
int total_age(const person* first);
size_t name_length(person value);
int combined(const person* value, int left, int right);
person make_person(const char* name, int age);
person* find_person(int age);
void rename_person(person* value, const char* name);

void move_point(point* value, int dx);
double sum_points(const point* points, size_t count);
void get_point(point* out);
extern point home;
extern person nobody;
extern point corners[2];
size_t returned_name_length(person (*make)(int age));
size_t later_name_length(person (*make)(int age), void (*meanwhile)(void));
int returned_point_x(const point* (*get)(void));
void visit_on_thread(void (*visit)(point value, bytes_40 bytes), point value,
                     bytes_40 bytes);

// How many bytes after its result a function overwrites.
typedef struct {
  uint8_t a;
  uint16_t b;
} __attribute__((packed)) packed_3;
int overrun_bytes_3(bytes_3 (*make)(void));
int overrun_packed_3(packed_3 (*make)(void));

typedef struct {
  int two[2];
  int four[4];
} arrays;
typedef struct {
  int_function f[1];
} int_functions;
typedef struct {
  double_function f[1];
} double_functions;
// In C++ it has a size.
#ifndef __cplusplus
typedef struct {
  int none[0];
} no_bytes;
int take_no_bytes(no_bytes value);
#endif
void advance_data(pointers* value, size_t bytes);
// To memory the caller frees.
void replace_data(pointers* value);

struct counted {
  int count;
  int values[];
};
int sum_counted(const struct counted* value);
int take_counted(struct counted value);
typedef struct {
  int a;
} __attribute__((aligned(16))) over_aligned;
int take_over_aligned(over_aligned value);
typedef struct {
  struct {
    unsigned long long : 64;
    double d;
  } value;
} padded;
double take_padded(padded value);
int read_over_aligned(const over_aligned* value);

// Declared and not defined.
int missing_function(void);
extern int missing_variable;

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // CALLS_H_
