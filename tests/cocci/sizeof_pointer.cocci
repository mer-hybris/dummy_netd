// sizeof of a pointer where the size of what it points to was meant
@@
type T;
T* p;
identifier f = {memset, memcpy, memmove, memcmp, g_strlcpy, strncpy, snprintf};
@@
* f(p, ..., sizeof(p), ...)
