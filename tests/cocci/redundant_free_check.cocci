// The glib release functions take NULL; a check before them is noise and
// often a sign the pointer was meant to be cleared too
@@
expression E;
identifier f = {g_free, g_strfreev, g_byte_array_unref, g_hash_table_destroy, g_main_loop_unref};
@@
* if (E != NULL) f(E);
@@
expression E;
identifier f = {g_free, g_strfreev, g_byte_array_unref, g_hash_table_destroy, g_main_loop_unref};
@@
* if (E) f(E);
