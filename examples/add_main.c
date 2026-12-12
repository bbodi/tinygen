/* Links against the add.o that add.c emits. */
#include <stdint.h>
#include <stdio.h>

int64_t add(int64_t a, int64_t b);

int main(void) {
    printf("add(40, 2) = %lld\n", (long long)add(40, 2));
    return add(40, 2) == 42 ? 0 : 1;
}
