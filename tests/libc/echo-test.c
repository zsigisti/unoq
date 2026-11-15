#include <stdio.h>
int main(int c, char **v) { for (int i = 1; i < c; i++) printf("%s%c", v[i], i + 1 < c ? ' ' : '\n'); return 7; }
