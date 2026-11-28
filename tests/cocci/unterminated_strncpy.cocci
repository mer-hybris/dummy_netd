// strncpy() over the whole destination leaves it unterminated when the
// source is at least that long
@@
expression D, S;
@@
* strncpy(D, S, sizeof(D))
