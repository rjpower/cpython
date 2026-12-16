/* Fast unicode equal function optimized for dictobject.c and setobject.c */

/* Return 1 if two unicode objects are equal, 0 if not.
 * unicode_eq() is called when the hash of two unicode objects is equal.
 */
Py_LOCAL_INLINE(int)
unicode_eq(PyObject *str1, PyObject *str2)
{
    Py_ssize_t len = PyUnicode_GET_LENGTH(str1);
    if (PyUnicode_GET_LENGTH(str2) != len) {
        return 0;
    }

    int kind = PyUnicode_KIND(str1);
    if (PyUnicode_KIND(str2) != kind) {
        return 0;
    }

    const void *data1 = PyUnicode_DATA(str1);
    const void *data2 = PyUnicode_DATA(str2);
    size_t nbytes = (size_t)len * (size_t)kind;
    if (nbytes <= 16) {
        if (nbytes == 0) {
            return 1;
        }
        const uint8_t *p1 = (const uint8_t *)data1;
        const uint8_t *p2 = (const uint8_t *)data2;
        if (nbytes >= 8) {
            uint64_t a0, b0, a1, b1;
            memcpy(&a0, p1, 8);
            memcpy(&b0, p2, 8);
            memcpy(&a1, p1 + nbytes - 8, 8);
            memcpy(&b1, p2 + nbytes - 8, 8);
            return ((a0 ^ b0) | (a1 ^ b1)) == 0;
        }
        if (nbytes >= 4) {
            uint32_t a0, b0, a1, b1;
            memcpy(&a0, p1, 4);
            memcpy(&b0, p2, 4);
            memcpy(&a1, p1 + nbytes - 4, 4);
            memcpy(&b1, p2 + nbytes - 4, 4);
            return ((a0 ^ b0) | (a1 ^ b1)) == 0;
        }
        return p1[0] == p2[0] &&
               p1[nbytes >> 1] == p2[nbytes >> 1] &&
               p1[nbytes - 1] == p2[nbytes - 1];
    }
    return (memcmp(data1, data2, nbytes) == 0);
}
