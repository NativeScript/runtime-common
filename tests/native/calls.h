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
int8_t call_int8(int8_t (*function)(uint8_t value), uint8_t value);
float call_float(float (*function)(float value), float value);
bool call_bool(bool (*function)(bool value), bool value);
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

// Declared and not defined.
int missing_function(void);
extern int missing_variable;

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // CALLS_H_
