/* Builtin _curses for the DaveOS CPython port.
 * Binds the libc terminfo entry points.  PyREPL only needs setupterm,
 * tigetstr, tparm, and the error exception. */

#include "Python.h"

#include <term.h>

static PyObject* CursesError;

static PyObject* curses_setupterm(PyObject* self, PyObject* args,
                                  PyObject* kwargs) {
  static char* kwlist[] = {"term", "fd", NULL};
  PyObject* term_obj = Py_None;
  int fd = -1;
  const char* term = NULL;
  int err = 0;

  (void)self;
  if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|Oi:setupterm", kwlist,
                                   &term_obj, &fd)) {
    return NULL;
  }
  if (term_obj != Py_None) {
    term = PyUnicode_AsUTF8(term_obj);
    if (term == NULL) {
      return NULL;
    }
  }
  if (setupterm((char*)term, fd, &err) != OK) {
    const char* msg = "setupterm: unknown error";
    if (err == 0) {
      msg = "setupterm: could not find terminal";
    } else if (err == -1) {
      msg = "setupterm: could not find terminfo database";
    }
    PyErr_SetString(CursesError, msg);
    return NULL;
  }
  Py_RETURN_NONE;
}

static PyObject* curses_tigetstr(PyObject* self, PyObject* args) {
  const char* cap;
  char* value;

  (void)self;
  if (!PyArg_ParseTuple(args, "s:tigetstr", &cap)) {
    return NULL;
  }
  value = tigetstr((char*)cap);
  if (value == NULL || value == (char*)-1) {
    Py_RETURN_NONE;
  }
  return PyBytes_FromString(value);
}

static PyObject* curses_tigetflag(PyObject* self, PyObject* args) {
  const char* cap;

  (void)self;
  if (!PyArg_ParseTuple(args, "s:tigetflag", &cap)) {
    return NULL;
  }
  return PyLong_FromLong(tigetflag((char*)cap));
}

static PyObject* curses_tigetnum(PyObject* self, PyObject* args) {
  const char* cap;

  (void)self;
  if (!PyArg_ParseTuple(args, "s:tigetnum", &cap)) {
    return NULL;
  }
  return PyLong_FromLong(tigetnum((char*)cap));
}

static PyObject* curses_tparm(PyObject* self, PyObject* args) {
  Py_buffer buf;
  int p0 = 0, p1 = 0, p2 = 0, p3 = 0, p4 = 0, p5 = 0, p6 = 0, p7 = 0, p8 = 0;
  char* text = NULL;
  char* expanded;
  PyObject* result;

  (void)self;
  if (!PyArg_ParseTuple(args, "y*|iiiiiiiii:tparm", &buf, &p0, &p1, &p2, &p3,
                        &p4, &p5, &p6, &p7, &p8)) {
    return NULL;
  }
  text = (char*)PyMem_Malloc((size_t)buf.len + 1);
  if (text == NULL) {
    PyBuffer_Release(&buf);
    return PyErr_NoMemory();
  }
  memcpy(text, buf.buf, (size_t)buf.len);
  text[buf.len] = '\0';
  PyBuffer_Release(&buf);
  expanded = tparm(text, p0, p1, p2, p3, p4, p5, p6, p7, p8);
  if (expanded == NULL) {
    PyMem_Free(text);
    PyErr_SetString(CursesError, "tparm() returned NULL");
    return NULL;
  }
  result = PyBytes_FromString(expanded);
  PyMem_Free(text);
  return result;
}

static PyMethodDef methods[] = {
    {"setupterm", (PyCFunction)curses_setupterm, METH_VARARGS | METH_KEYWORDS,
     "Initialize the terminal."},
    {"tigetstr", curses_tigetstr, METH_VARARGS,
     "Return a string capability, or None."},
    {"tigetflag", curses_tigetflag, METH_VARARGS, "Return a boolean capability."},
    {"tigetnum", curses_tigetnum, METH_VARARGS, "Return a numeric capability."},
    {"tparm", curses_tparm, METH_VARARGS, "Expand a parameterized capability."},
    {NULL, NULL, 0, NULL},
};

static struct PyModuleDef moduledef = {
    PyModuleDef_HEAD_INIT, "_curses", "Terminfo via libc.", -1, methods,
};

PyObject* PyInit__curses(void) {
  PyObject* module = PyModule_Create(&moduledef);
  if (module == NULL) {
    return NULL;
  }
  CursesError = PyErr_NewException("_curses.error", NULL, NULL);
  if (CursesError == NULL ||
      PyModule_AddObjectRef(module, "error", CursesError) < 0) {
    Py_XDECREF(CursesError);
    Py_DECREF(module);
    return NULL;
  }
  return module;
}
