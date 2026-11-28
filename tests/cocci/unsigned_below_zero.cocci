// An unsigned value compared below zero: the error check never fires
@@
unsigned int u;
unsigned long ul;
size_t s;
@@
(
* u < 0
|
* ul < 0
|
* s < 0
)
