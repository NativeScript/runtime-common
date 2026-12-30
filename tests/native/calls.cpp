#include "calls.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <thread>

struct handle {
  std::string name;
};

namespace {
void (*currentListener)(int, const char*) = nullptr;
int Add(int left, int right) { return left + right; }
const point kOrigin = {3, 4.5};
}  // namespace

namespace {

template <typename Struct>
int Overrun(Struct (*make)()) {
  alignas(8) uint8_t memory[sizeof(Struct) + 8];
  std::memset(memory, 0xaa, sizeof(memory));
  // Constructed in place: `memory` is what the function returns into.
  new (memory) Struct(make());
  int overrun = 0;
  for (size_t i = sizeof(Struct); i < sizeof(memory); i++) {
    overrun += memory[i] != 0xaa;
  }
  return overrun;
}

}  // namespace

extern "C" {

#pragma GCC visibility push(default)

bool echo_bool(bool value) { return value; }
int8_t echo_int8(int8_t value) { return value; }
uint8_t echo_uint8(uint8_t value) { return value; }
int16_t echo_int16(int16_t value) { return value; }
uint16_t echo_uint16(uint16_t value) { return value; }
int32_t echo_int32(int32_t value) { return value; }
uint32_t echo_uint32(uint32_t value) { return value; }
int64_t echo_int64(int64_t value) { return value; }
uint64_t echo_uint64(uint64_t value) { return value; }
long echo_long(long value) { return value; }
unsigned long echo_ulong(unsigned long value) { return value; }
float echo_float(float value) { return value; }
double echo_double(double value) { return value; }
enum color echo_color(enum color value) { return value; }

double weigh(int8_t a, double b, int64_t c, float d, uint16_t e, double f,
             int32_t g, float h, uint8_t i, int64_t j, double k, int16_t l,
             float m, uint64_t n, double o, bool p, int32_t q, double r) {
  return a * 1 + b * 2 + static_cast<double>(c) * 3 + d * 4 + e * 5 + f * 6 +
         g * 7 + h * 8 + i * 9 + static_cast<double>(j) * 10 + k * 11 + l * 12 +
         m * 13 + static_cast<double>(n) * 14 + o * 15 + p * 16 + q * 17 +
         r * 18;
}

size_t string_length(const char* text) { return std::strlen(text); }
int first_byte(const char* text) {
  return text == nullptr ? -1 : static_cast<unsigned char>(text[0]);
}
bool are_equal(const char* left, const char* right) {
  return std::strcmp(left, right) == 0;
}
const char* greet(const char* name) {
  static std::string greeting;
  greeting = std::string("Hello, ") + name;
  return greeting.c_str();
}
const char* no_string(void) { return nullptr; }

void* echo_pointer(void* pointer) { return pointer; }
void fill(void* memory, int byte, size_t size) {
  std::memset(memory, byte, size);
}
int sum(const int* values, size_t count) {
  int total = 0;
  for (size_t i = 0; i < count; i++) {
    total += values[i];
  }
  return total;
}
int sum_four(const int values[4]) { return sum(values, 4); }
void store_int(int* out) { *out = 42; }
void store_double(double* out) { *out = 2.5; }
void store_string(const char** out) { *out = "stored"; }
int string_through(const char* const* text) { return first_byte(*text); }

int open_handle(const char* name, handle** out) {
  *out = new handle{name};
  return 0;
}
const char* handle_name(handle* value) { return value->name.c_str(); }
int close_handle(handle* value) {
  delete value;
  return 0;
}

const point* origin(void) { return &kOrigin; }
double point_y(const point* value) { return value->y; }
point by_value(point value) { return value; }

int apply(operation op, int left, int right) { return op(left, right); }
operation adder(void) { return Add; }
bool are_same_function(operation left, operation right) {
  return left == right;
}
int apply_twice(operation first, operation second, int value) {
  return second(first(value, 1), 2);
}
void each(const int* values, size_t count, void (*visit)(int, void*),
          void* context) {
  for (size_t i = 0; i < count; i++) {
    visit(values[i], context);
  }
}
size_t returned_length(const char* (*name)(int), int index) {
  const char* text = name(index);
  return text == nullptr ? 0 : std::strlen(text);
}
size_t first_returned_length(const char* (*first)(int),
                             const char* (*second)(int),
                             void (*meanwhile)(void)) {
  const char* text = first(1);
  second(2);
  meanwhile();
  return std::strlen(text);
}
int8_t call_int8(int8_t (*function)(uint8_t), uint8_t value) {
  return function(value);
}
float call_float(float (*function)(float), float value) {
  return function(value);
}
int visit_int_function(int (*visit)(const int_function*)) {
  const int_function twice = [](int value) { return value * 2; };
  return visit(&twice);
}
int visit_double_function(int (*visit)(const double_function*)) {
  const double_function twice = [](double value) { return value * 2; };
  return visit(&twice);
}
bool call_bool(bool (*function)(bool), bool value) { return function(value); }
int64_t call_int64(int64_t (*function)(uint64_t), uint64_t value) {
  return function(value);
}

void set_listener(void (*listener)(int, const char*)) {
  currentListener = listener;
}
void fire(int event) {
  if (currentListener != nullptr) {
    currentListener(event, "event");
  }
}
void fire_on_thread(int event) { std::thread(fire, event).join(); }
int apply_on_thread(operation op, int left, int right) {
  int result = -1;
  std::thread([&] { result = op(left, right); }).join();
  return result;
}

int counter = 7;
int bump_counter(void) { return ++counter; }
extern const int primes[5] = {2, 3, 5, 7, 11};
int grid[2][3] = {{1, 2, 3}, {4, 5, 6}};
const char* label = "first";
operation current_operation = Add;

#define SHAPE(type)                                                            \
  type pick_##type(int8_t a, type first, double b, type second, int64_t c,     \
                   int which, sentinels* seen) {                               \
    *seen = {a, b, c};                                                         \
    return which == 0 ? first : second;                                        \
  }                                                                            \
  type late_##type(int64_t i1, int64_t i2, int64_t i3, int64_t i4, int64_t i5, \
                   double d1, double d2, double d3, double d4, double d5,      \
                   double d6, type first, type second, type third, int8_t a,   \
                   double b, int64_t c, int which, sentinels* seen) {          \
    *seen = {a, b + d1 + d2 + d3 + d4 + d5 + d6, c + i1 + i2 + i3 + i4 + i5};  \
    return which == 0 ? first : which == 1 ? second : third;                   \
  }                                                                            \
  type call_##type(type (*function)(int8_t, type, double, type, int64_t),      \
                   type first, type second) {                                  \
    return function(-1, first, 2.5, second, int64_t{1} << 40);                 \
  }
EACH_SHAPE(SHAPE)
#undef SHAPE

int total_age(const person* first) {
  int total = 0;
  for (; first != nullptr; first = first->next) {
    total += first->age;
  }
  return total;
}
size_t name_length(person value) { return std::strlen(value.name); }
int combined(const person* value, int left, int right) {
  return value->combine(left, right);
}
person make_person(const char* name, int age) {
  static std::string kept;
  kept = name;
  person result = {};
  result.name = kept.c_str();
  result.age = age;
  result.weights[1] = 0.5;
  result.places[1].x = 7;
  return result;
}
person* find_person(int age) {
  static person found = {};
  found.name = "found";
  found.age = age;
  return age < 0 ? nullptr : &found;
}
void rename_person(person* value, const char* name) { value->name = name; }

void move_point(point* value, int dx) { value->x += dx; }
double sum_points(const point* points, size_t count) {
  double total = 0;
  for (size_t i = 0; i < count; i++) {
    total += points[i].x + points[i].y;
  }
  return total;
}
void get_point(point* out) { *out = {8, 9.5}; }
point home = {1, 2};
person nobody = {};
point corners[2] = {{1, 2}, {3, 4}};
size_t returned_name_length(person (*make)(int)) {
  const char* name = make(1).name;
  return name == nullptr ? 0 : std::strlen(name);
}
size_t later_name_length(person (*make)(int), void (*meanwhile)(void)) {
  const person made = make(1);
  meanwhile();
  return std::strlen(made.name) + std::strlen(made.next->name);
}
int returned_point_x(const point* (*get)(void)) { return get()->x; }
void visit_on_thread(void (*visit)(point, bytes_40), point value,
                     bytes_40 bytes) {
  std::thread(visit, value, bytes).join();
}

int sum_counted(const struct counted* value) {
  return sum(value->values, static_cast<size_t>(value->count));
}
int take_counted(struct counted value) { return value.count; }
int take_over_aligned(over_aligned value) { return value.a; }
double take_padded(padded value) { return value.value.d; }
int read_over_aligned(const over_aligned* value) {
  return reinterpret_cast<uintptr_t>(value) % 16 == 0 ? value->a : -1;
}

void advance_data(pointers* value, size_t bytes) {
  value->data = static_cast<char*>(value->data) + bytes;
}
void replace_data(pointers* value) { value->data = std::malloc(8); }
int overrun_bytes_3(bytes_3 (*make)(void)) { return Overrun(make); }
int overrun_packed_3(packed_3 (*make)(void)) { return Overrun(make); }

#pragma GCC visibility pop

}  // extern "C"
