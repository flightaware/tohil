// tohil C interface library
//
// ...contains all the C code for both Python and TCL
//
// GO TOE HEELS
//
// There is also python support code in pysrc/tohil,
// and TCL support code in tclsrc
//
// https://github.com/flightaware/tohil
//

// include Python.h before including any standard header files
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <object.h>

#include <tcl.h>

#include <assert.h>
#include <dlfcn.h>

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

#define STREQU(a, b) (*(a) == *(b) && strcmp((a), (b)) == 0)

// name we use for keeping track of python interpreter from tcl
// using tcl's Tcl_GetAssocData and friends
// a pointer to the python subinterpreter's associated with this tcl interpreter
#define TOHIL_ASSOC_PYTERPS "tohil_pyterps"

// name we use to stash pointer to tcl interp in python interp
#define TOHIL_TCL_INTERP_STASH_NAME "_tohil_interp"

// name we use for the python capsule that holds the tcl interpreter
// pointer for python
#define TCL_TCL_INTERP_CAPSULE_NAME "tohil.interp"

// For Tcl 8.6 and 9 compatibility
// This is handled by tclconfig for Tcl, but it is still needed for python
#ifndef TCL_SIZE_MAX
#define Tcl_Size int
#define TCL_SIZE_MAX INT_MAX
#endif

typedef struct {
    PyThreadState *parent;
    PyThreadState *child;
} TohilPyterps;

// The Tcl library and Python extension can be distinct dynamic images.
// Publish the Python image's types without changing the existing association.
#define TOHIL_ASSOC_TYPES "tohil_python_types"
#define TOHIL_ASSOC_OWNER "tohil_interp_owner"

// forward definitions

// tclobj python data type that consists of a standard python
// object header and then our sole addition, a pointer to
// a Tcl_Obj.  we dig into tclobj using the tcl C api in our
// methods and functions that implement the type.
typedef struct {
    PyObject_HEAD;
    PyObject *to;
    Tcl_Interp *interp;
    PyObject *owner;
    Tcl_Obj *tclvar;
    Tcl_Obj *tclobj;
} TohilTclObj;

int TohilTclObj_Check(PyObject *pyObj);
int TohilTclDict_Check(PyObject *pyObj);
static PyTypeObject TohilTclObjType;
static PyTypeObject TohilTclObj_IterType;

int TohilTclDict_Check(PyObject *pyObj);
static PyTypeObject TohilTclDictType;
static PyObject *TohilTclDict_FromTclObj(Tcl_Interp *interp, Tcl_Obj *obj);

static Tcl_Obj *TohilTclObj_objptr(TohilTclObj *self);
static int TohilTclObj_stuff_var(TohilTclObj *self, Tcl_Obj *obj);

static int Tohil_ReturnExceptionToTcl(Tcl_Interp *interp, PyThreadState *prior, char *description);

static PyObject *tohil_python_return(Tcl_Interp *, int tcl_result, PyObject *toType, Tcl_Obj *resultObj);

static int tohil_mod_exec(PyObject *m);

static PyObject *TohilTclObj_FromTclObj(Tcl_Interp *interp, Tcl_Obj *obj);

typedef struct {
    Tcl_Interp *interp;
    PyObject *owner;
} TohilModuleState;

// Python-created interpreters are owned by a shared capsule. The module,
// wrappers and cursors keep it alive. Tcl-created interpreters own themselves.
static PyObject *
interp_owner(Tcl_Interp *interp)
{
    PyObject *owner = Tcl_GetAssocData(interp, TOHIL_ASSOC_OWNER, NULL);
    Py_XINCREF(owner);
    return owner;
}

static void
delete_python_interp(PyObject *capsule)
{
    // Tcl interpreters can only be destroyed by their creating thread.
    if (PyCapsule_GetContext(capsule) != Tcl_GetCurrentThread())
        return;
    Tcl_Interp *interp = PyCapsule_GetPointer(capsule, TCL_TCL_INTERP_CAPSULE_NAME);
    if (interp) {
        Tcl_DeleteAssocData(interp, TOHIL_ASSOC_OWNER);
        Tcl_DeleteInterp(interp);
    }
}


#define tohilstate(o) ((TohilModuleState *)PyModule_GetState(o))

// TCL library begins here

#define TOHIL_NONE_SENTINEL "tohil::NONE"


// tohil_TclObjIsNoneSentinel - return true if a Tcl object matches the
// tohil "none" sentinel, else false. A non-null sentinel overrides the
// default.
static int
tohil_TclObjIsNoneSentinel(Tcl_Obj *obj, const char *sentinel)
{
    char *tclString = Tcl_GetString(obj);
    if (sentinel == NULL)
        sentinel = TOHIL_NONE_SENTINEL;
    return (STREQU(tclString, sentinel));
}

//
// tohil_TclObjToUTF8DString - convert a Tcl object (string in WTF-8) to real UTF-8
// for Python. Use a DString for buffering.
//
static char *
tohil_TclObjToUTF8DString(Tcl_Interp *interp, Tcl_Obj *obj, Tcl_DString *ds)
{
    static Tcl_Encoding utf8encoding = NULL;
    if (!utf8encoding)
        utf8encoding = Tcl_GetEncoding(interp, "utf-8");
    Tcl_Size tclStringLen;
    char *tclString = Tcl_GetStringFromObj(obj, &tclStringLen);
    return Tcl_UtfToExternalDString(utf8encoding, tclString, tclStringLen, ds);
}

//
// tohil_UTF8ToTclDString - convert a Python utf-8 string to a Tcl "WTF-8" string.
// Use a DString for buffering.
//
static char *
tohil_UTF8ToTclDString(Tcl_Interp *interp, const char *utf8String, Tcl_Size utf8StringLen, Tcl_DString *ds)
{
    static Tcl_Encoding utf8encoding = NULL;
    if (!utf8encoding)
        utf8encoding = Tcl_GetEncoding(interp, "utf-8");

    return Tcl_ExternalToUtfDString(utf8encoding, utf8String, utf8StringLen, ds);
}

//
// tohil_UndentPython - remove consistent indenting from a python code block
//
static int
tohil_UndentPython(Tcl_Interp *interp, char *string)
{
    char *indent = malloc(strlen(string) + 1);
    if (!indent) {
        PyErr_NoMemory();
        return TCL_ERROR;
    }
    char *code_ptr = string;
    char *indent_ptr = indent;
    int seen_code = 0;

    // look for indent
    while (*code_ptr) {
        // skip blank lines
        if (*code_ptr == '\n') {
            ++code_ptr;
            indent_ptr = indent;
            continue;
        }
        // Even on Windows
        if (code_ptr[0] == '\r' && code_ptr[1] == '\n') {
            code_ptr += 2;
            indent_ptr = indent;
            continue;
        }
        // Got some code, we have an indent
        if (!isspace((unsigned char)*code_ptr)) {
            seen_code = 1;
            *indent_ptr = '\0';
            break;
        }
        // Copy blanks into indent;
        *indent_ptr++ = *code_ptr++;
    }

    // Empty code block, so just pass it back unchanged.
    if (!seen_code) {
        free(indent);
        return TCL_OK;
    }

    // walk string deleting indent on every line
    //
    // It has already been deleted and copied into the indent buffer
    // for the first line, so we only start the check when we see a
    // new newline.
    //
    char *working_ptr = string;
    while (*code_ptr) {
        char c = *working_ptr++ = *code_ptr++;
        if (c == '\n') {
            indent_ptr = indent;
            while (*indent_ptr && *code_ptr) {
                // Look for mismatches
                if (*indent_ptr != *code_ptr) {
                    // Fast forward to end of line
                    while (*code_ptr != '\n' && isspace((unsigned char)*code_ptr))
                        code_ptr++;
                    // Mismatch on blank line, ignore
                    if (!*code_ptr || *code_ptr == '\n')
                        break;
                    Tcl_SetResult(interp, "can't undent Python block (possibly mixed spaces and tabs)", TCL_STATIC);
                    free(indent);
                    return TCL_ERROR;
                }
                ++indent_ptr;
                ++code_ptr;
            }
        }
    }
    *working_ptr = '\0';

    // free indent
    free(indent);
    return TCL_OK;
}

// All conversion helpers that return Tcl_Obj * give the caller one
// reference, even for an existing wrapper. Consumers release it on every
// exit, including after handing the value to a Tcl container or result.
static Tcl_Obj *
retain_obj(Tcl_Obj *obj)
{
    if (obj != NULL)
        Tcl_IncrRefCount(obj);
    return obj;
}

static void
release_obj(Tcl_Obj *obj)
{
    if (obj != NULL)
        Tcl_DecrRefCount(obj);
}

static PyObject *
tcl_string(Tcl_Interp *interp, Tcl_Obj *obj)
{
    Tcl_DString ds;
    const char *utf8 = tohil_TclObjToUTF8DString(interp, obj, &ds);
    PyObject *value = PyUnicode_DecodeUTF8(utf8, Tcl_DStringLength(&ds), "strict");
    Tcl_DStringFree(&ds);
    return value;
}

static void
tcl_error(Tcl_Interp *interp, PyObject *exception)
{
    PyObject *msg = tcl_string(interp, Tcl_GetObjResult(interp));
    if (msg != NULL) {
        PyErr_SetObject(exception, msg);
        Py_DECREF(msg);
    }
}

static Tcl_Obj *
python_string(Tcl_Interp *interp, PyObject *value)
{
    Py_ssize_t size;
    const char *bytes = PyUnicode_AsUTF8AndSize(value, &size);
    if (bytes == NULL)
        return NULL;
    if (size > TCL_SIZE_MAX) {
        PyErr_SetString(PyExc_OverflowError, "string exceeds Tcl size limit");
        return NULL;
    }
    Tcl_DString ds;
    const char *str = tohil_UTF8ToTclDString(interp, bytes, (Tcl_Size)size, &ds);
    Tcl_Obj *obj = retain_obj(Tcl_NewStringObj(str, Tcl_DStringLength(&ds)));
    Tcl_DStringFree(&ds);
    return obj;
}

static Tcl_Obj *
variable_name(Tcl_Interp *interp, PyObject *name)
{
    if (!PyUnicode_Check(name)) {
        PyErr_SetString(PyExc_TypeError, "variable name must be a string");
        return NULL;
    }
    Py_ssize_t size;
    const char *utf8 = PyUnicode_AsUTF8AndSize(name, &size);
    if (!utf8)
        return NULL;
    // unset uses Tcl's C-string variable API; accepting NUL here would
    // address a different variable than getvar or setvar.
    if (memchr(utf8, 0, size)) {
        PyErr_SetString(PyExc_ValueError, "variable name contains NUL");
        return NULL;
    }
    return python_string(interp, name);
}

// Dictionary values are wrappers for to=dict, strings for Tcl -kwlist.
static PyObject *
tcl_list_to_python(Tcl_Interp *interp, Tcl_Obj *input, PyObject *type, int stringValues)
{
    Tcl_Obj **items;
    Tcl_Size count;
    if (Tcl_ListObjGetElements(interp, input, &count, &items) != TCL_OK) {
        tcl_error(interp, PyExc_TypeError);
        return NULL;
    }
    int dict = type == (PyObject *)&PyDict_Type;
    if (dict && count % 2 != 0) {
        PyErr_SetString(PyExc_TypeError, "list doesn't have an even number of elements");
        return NULL;
    }

    PyObject *result;
    if (dict)
        result = PyDict_New();
    else if (type == (PyObject *)&PySet_Type)
        result = PySet_New(NULL);
    else if (type == (PyObject *)&PyTuple_Type)
        result = PyTuple_New(count);
    else
        result = PyList_New(count);
    if (result == NULL)
        return NULL;

    for (Tcl_Size i = 0; i < count; i++) {
        PyObject *item = tcl_string(interp, items[i]);
        if (item == NULL)
            goto fail;
        if (dict) {
            Tcl_Obj *obj = items[++i];
            PyObject *value = stringValues ? tcl_string(interp, obj) : TohilTclObj_FromTclObj(interp, obj);
            int rc = value ? PyDict_SetItem(result, item, value) : -1;
            Py_XDECREF(value);
            Py_DECREF(item);
            if (rc < 0)
                goto fail;
        } else if (PySet_Check(result)) {
            int rc = PySet_Add(result, item);
            Py_DECREF(item);
            if (rc < 0)
                goto fail;
        } else if (PyTuple_Check(result)) {
            PyTuple_SET_ITEM(result, i, item);
        } else {
            PyList_SET_ITEM(result, i, item);
        }
    }
    return result;
fail:
    Py_DECREF(result);
    return NULL;
}

static Tcl_Obj *pyObjToTcl(Tcl_Interp *, PyObject *);

static Tcl_Obj *
python_container(Tcl_Interp *interp, PyObject *input, int mapping)
{
    if (Py_EnterRecursiveCall(" while converting a container to Tcl"))
        return NULL;
    PyObject *items = mapping ? PyMapping_Items(input) : NULL;
    PyObject *iter = mapping && !items ? NULL : PyObject_GetIter(mapping ? items : input);
    Py_XDECREF(items);
    Tcl_Obj *result = NULL;
    if (!iter)
        goto done;
    result = retain_obj(mapping ? Tcl_NewDictObj() : Tcl_NewListObj(0, NULL));
    PyObject *item;
    while ((item = PyIter_Next(iter)) != NULL) {
        Tcl_Obj *key = NULL, *value = NULL;
        if (mapping) {
            if (!PyTuple_Check(item) || PyTuple_GET_SIZE(item) != 2) {
                PyErr_SetString(PyExc_TypeError, "expected mapping items to be key/value pairs");
            } else {
                key = pyObjToTcl(interp, PyTuple_GET_ITEM(item, 0));
                if (key)
                    value = pyObjToTcl(interp, PyTuple_GET_ITEM(item, 1));
            }
        } else {
            value = pyObjToTcl(interp, item);
        }
        Py_DECREF(item);
        if (!value) {
            release_obj(key);
            goto fail;
        }
        int rc = mapping ? Tcl_DictObjPut(interp, result, key, value)
                         : Tcl_ListObjAppendElement(interp, result, value);
        release_obj(key);
        release_obj(value);
        if (rc != TCL_OK) {
            tcl_error(interp, PyExc_ValueError);
            goto fail;
        }
    }
    if (!PyErr_Occurred())
        goto done;
fail:
    release_obj(result);
    result = NULL;
done:
    Py_XDECREF(iter);
    Py_LeaveRecursiveCall();
    return result;
}

static Tcl_Obj *
pyObjToTcl(Tcl_Interp *interp, PyObject *value)
{
    if (value == Py_None)
        return retain_obj(Tcl_NewObj());
    if (PyBool_Check(value))
        return retain_obj(Tcl_NewBooleanObj(value == Py_True));
    if (PyUnicode_Check(value))
        return python_string(interp, value);
    if (PyBytes_Check(value)) {
        Py_ssize_t n = PyBytes_GET_SIZE(value);
        if (n > TCL_SIZE_MAX) {
            PyErr_SetString(PyExc_OverflowError, "byte array exceeds Tcl size limit");
            return NULL;
        }
        return retain_obj(Tcl_NewByteArrayObj((const unsigned char *)PyBytes_AS_STRING(value), (Tcl_Size)n));
    }
    if (PyLong_Check(value)) {
        int overflow = 0;
        long long number = PyLong_AsLongLongAndOverflow(value, &overflow);
        if (PyErr_Occurred())
            return NULL;
        if (!overflow)
            return retain_obj(Tcl_NewWideIntObj(number));
        // Keep the exact decimal representation of Python bignums.
    } else if (PyFloat_Check(value)) {
        return retain_obj(Tcl_NewDoubleObj(PyFloat_AS_DOUBLE(value)));
    } else {
        PyTypeObject **types = Tcl_GetAssocData(interp, TOHIL_ASSOC_TYPES, NULL);
        if (types && (PyObject_TypeCheck(value, types[0]) || PyObject_TypeCheck(value, types[1]))) {
            TohilTclObj *wrapper = (TohilTclObj *)value;
            return retain_obj(TohilTclObj_objptr(wrapper));
        }
        if (PyDict_Check(value))
            return python_container(interp, value, 1);
        if (PyMapping_Check(value) && !PyList_Check(value) && !PyTuple_Check(value)) {
            PyObject *keys = PyObject_GetAttrString(value, "keys");
            if (keys) {
                Py_DECREF(keys);
                return python_container(interp, value, 1);
            }
            if (!PyErr_ExceptionMatches(PyExc_AttributeError))
                return NULL;
            PyErr_Clear();
        }
        if (PySequence_Check(value) || PyAnySet_Check(value))
            return python_container(interp, value, 0);
    }
    PyObject *str = PyLong_Check(value) ? PyNumber_ToBase(value, 10) : PyObject_Str(value);
    if (!str)
        return NULL;
    Tcl_Obj *obj = python_string(interp, str);
    Py_DECREF(str);
    return obj;
}

static PyObject *
convert_python_value(Tcl_Interp *interp, PyObject *input, PyObject *to)
{
    Tcl_Obj *obj = pyObjToTcl(interp, input);
    if (!obj)
        return NULL;
    PyObject *result = tohil_python_return(interp, TCL_OK, to, obj);
    release_obj(obj);
    return result;
}

static int
set_python_result(Tcl_Interp *interp, PyObject *value)
{
    Tcl_Obj *result = pyObjToTcl(interp, value);
    if (!result)
        return TCL_ERROR;
    Tcl_SetObjResult(interp, result);
    release_obj(result);
    return TCL_OK;
}

//
// restore the python subinterpreter associated with the specified thread state
//
static void
tohil_restore_subinterp(PyThreadState *prior)
{
    // it seems like you could just PyThreadState_Swap and let
    // that code deal with if you're swapping to the thread state
    // that's already current, but from inspection it looks to do
    // a lot so we try to optimize here.  if we're wrong then simplify here.

    // at startup PyThreadState_Get() can return NULL, don't switch
    // the threadstate to NULL; just go on
    if (prior == NULL)
        return;

    PyThreadState *current = PyThreadState_Get();

    if (prior != current) {
        PyThreadState_Swap(prior);
    }
}

// tohil_tcl_return - you call this routine when you are returning to
//   tcl after having done some work.  it restores the python thread
//   state and returns the specified Tcl return code.
//
//   it checks to make sure you aren't trying to return to Tcl with an
//   unhandled Python exception, which if you did and we didn't check,
//   it would just cause the next innocent Python thing attempted to get
//   fingered for the error.
//
static int
tohil_tcl_return(Tcl_Interp *interp, PyThreadState *prior, int tcl_result)
{
    // check for an unhandled python exception -- that should not happen
    // and if it does it indicates a bug in Tohil.
    if (PyErr_Occurred() != NULL) {
        return Tohil_ReturnExceptionToTcl(interp, prior, "Tohil C code returned to Tcl with an unhandled Python exception");
    }

    tohil_restore_subinterp(prior);
    return tcl_result;
}

//
// Tohil_ReturnTclError - return a tcl error to the tcl interpreter
//   with the specified string as an error message
//
static int
Tohil_ReturnTclError(Tcl_Interp *interp, PyThreadState *prior, char *string)
{
    Tcl_SetObjResult(interp, Tcl_NewStringObj(string, -1));
    return tohil_tcl_return(interp, prior, TCL_ERROR);
}

// This is the last Python error boundary. Formatting can itself fail,
// so use a plain Tcl fallback and never recurse into the handler.
static int
return_python_error(Tcl_Interp *interp, PyThreadState *prior, const char *description, int startup)
{
    PyObject *type = NULL, *value = NULL, *trace = NULL;
    PyObject *handler = NULL, *details = NULL, *message = NULL;
    Tcl_Obj *code = NULL, *info = NULL, *text = NULL;

    PyErr_Fetch(&type, &value, &trace);
    if (type != NULL) {
        PyErr_NormalizeException(&type, &value, &trace);
        if (value)
            message = PyObject_Str(value);
        if (message)
            text = python_string(interp, message);
    }
    if (text && !startup) {
        PyObject *module = PyImport_AddModule("tohil"); // borrowed
        if (module)
            handler = PyObject_GetAttrString(module, "handle_exception");
        if (handler)
            details = PyObject_CallFunctionObjArgs(handler, type, value, trace ? trace : Py_None, NULL);
        if (details && PyTuple_Check(details) && PyTuple_GET_SIZE(details) == 2) {
            code = pyObjToTcl(interp, PyTuple_GET_ITEM(details, 0));
            if (code)
                info = pyObjToTcl(interp, PyTuple_GET_ITEM(details, 1));
        }
    }
    Py_XDECREF(details);
    Py_XDECREF(handler);
    Py_XDECREF(message);
    Py_XDECREF(trace);
    Py_XDECREF(value);
    Py_XDECREF(type);
    PyErr_Clear();

    Tcl_SetObjResult(interp, text ? text : Tcl_NewStringObj("Python exception (unable to format)", -1));
    Tcl_AddErrorInfo(interp, " (");
    Tcl_AddErrorInfo(interp, description);
    Tcl_AddErrorInfo(interp, ")");
    if (code)
        Tcl_SetObjErrorCode(interp, code);
    if (info)
        Tcl_AppendObjToErrorInfo(interp, info);
    release_obj(code);
    release_obj(info);
    release_obj(text);
    tohil_restore_subinterp(prior);
    return TCL_ERROR;
}

static int
Tohil_ReturnExceptionToTcl(Tcl_Interp *interp, PyThreadState *prior, char *description)
{
    return return_python_error(interp, prior, description, 0);
}

//
// subinterpreter support
//

enum SubinterpType { TclParent, PythonParent, TclChild };

//
// this is called when a tcl interpreter is deleted
//
static void
tohil_delete_subinterp(ClientData clientData, Tcl_Interp *interp)
{
    // unless this python interpreter started the whole thing, end the python
    // interpreter associated with this interpreter, because this interpreter
    // is going bye-bye.
    //
    // we don't want to delete the python interpreter that started everything
    // with import tohil, because we belong to it, not the other way around.
    TohilPyterps *pyterps = (TohilPyterps *)clientData;
    assert(pyterps != NULL);
    // printf("tohil_delete_subinterp: tcl interp %p, parent python interp %p, subinterp %p\n", interp, pyterps->parent, pyterps->child);
    assert(pyterps->parent != NULL);

    if (pyterps->parent != pyterps->child) {
        PyThreadState *prior = PyThreadState_Swap(pyterps->child);
        Py_EndInterpreter(pyterps->child);
        PyThreadState_Swap(prior == pyterps->child ? pyterps->parent : prior);
    }
    ckfree(pyterps);
}

// this is called to associate a subinterpreter with a tcl interpreter
static void
tohil_associate_subinterp(Tcl_Interp *interp, PyThreadState *parent, PyThreadState *child)
{
    // stash the python subinterpreter thread state pointer (it might also be the
    // main interpreter) in the tcl interpreter's C-side "associated data" cache,
    // so that we can find it later through the tcl interpreter when tohil needs to
    // do something with it
    TohilPyterps *pyterps = (TohilPyterps *)ckalloc(sizeof(TohilPyterps));
    pyterps->parent = parent;
    pyterps->child = child;
    Tcl_SetAssocData(interp, TOHIL_ASSOC_PYTERPS, tohil_delete_subinterp, (ClientData)pyterps);
    // printf("tohil_associate_subinterp: tcl interpreter %p, parent %p, child %p\n", interp, parent, child);
}

// this is called to see if there's a subinterpreter associated with a tcl interpreter
static int
tohil_subinterp_is_set(Tcl_Interp *interp)
{
    return (PyThreadState *)Tcl_GetAssocData(interp, TOHIL_ASSOC_PYTERPS, NULL) != NULL;
}

//
// swap to the python subinterpreter associated with this tcl interpreter
//
static PyThreadState *
tohil_swap_subinterp(Tcl_Interp *interp)
{
    TohilPyterps *pyterps = (TohilPyterps *)Tcl_GetAssocData(interp, TOHIL_ASSOC_PYTERPS, NULL);
    assert(pyterps != NULL);
    PyThreadState *prior = PyThreadState_Get();
    assert(prior != NULL); // i think a python interpreter has to exist to get here
    if (pyterps->child != prior) {
        // printf("tohil_swap_subinterp %p, swapping subinterpreter to %p\n", interp, pyterps->child);
        PyThreadState_Swap(pyterps->child);
    }
    return prior;
}

//
// tohil_setup_subinterp - setup the python subinterpreter and hook
//  it up to tohil.
//
//  If invoked with PythonParent, it means python is the parent.
//  Set this interpreter's "subinterpreter" to python's main
//  interpreter and set a second assoc data item to indicate
//  that it's the parent, so as not to delete it if our
//  interpreter gets deleted.
//
//  When a new subinterpreter is created, Python switches the thread state
//  to the new interpreter.  Because of this, tohil_setup_subinterp returns
//  the Python thread state that was active when it was called, and
//  the caller is expected to keep track of that thread state pointer
//  and swap it back in when it's done.
//
//  The one exception to this is in tohil_mod_exec where the code knows
//  that the Python interpreter being created is the parent Python
//  interpreter, i.e. not a subinterpreter, and there is no prior thread stated
//  to save or restore.
//
static PyThreadState *
tohil_setup_subinterp(Tcl_Interp *interp, enum SubinterpType subtype)
{
    PyThreadState *parent = PyThreadState_Get();
    PyThreadState *child = NULL;

    switch (subtype) {
    case PythonParent:
        // for when tohil has initialized tcl from scratch because python is the parent
        // printf("tohil_setup_subinterp: interp %p, PythonParent\n", interp);
        tohil_associate_subinterp(interp, parent, parent);
        break;

    case TclParent:
        // for when tohil has initialized python from scratch because tcl is the parent
        // printf("tohil_setup_subinterp: interp %p, TclParent\n", interp);
        tohil_associate_subinterp(interp, parent, parent);
        break;

    case TclChild:
        // for when python is already present either by being the parent or
        // having been started by tohil, and the passed-in tcl interpreter
        // doesn't have a python subinterper attached to it,
        // we create a subinterpreter
        child = Py_NewInterpreter();
        if (child == NULL)
            return NULL;
        // printf("tohil_setup_subinterp: interp %p, TclChild, set child to new python interpreter %p\n", interp, child);
        tohil_associate_subinterp(interp, parent, child);
        break;
    }
    return parent;
}

//
// call python from tcl with very explicit arguments versus
//   slamming stuff through eval
//
static int
TohilCall_Cmd(ClientData clientData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    PyThreadState *prior = tohil_swap_subinterp(interp);

    PyObject *kwargs = NULL, *fn = NULL, *args = NULL, *result = NULL;
    Tcl_Obj *sentinel = NULL;
    int pos = 1, status = TCL_ERROR;
    char *description = "error in python object call";

    while (pos < objc) {
        const char *option = Tcl_GetString(objv[pos]);
        if (STREQU(option, "-kwlist")) {
            if (pos + 2 >= objc || kwargs)
                goto wrongargs;
            kwargs = tcl_list_to_python(interp, objv[pos + 1], (PyObject *)&PyDict_Type, 1);
            if (!kwargs)
                goto done;
        } else if (STREQU(option, "-nonevalue")) {
            if (pos + 2 >= objc || sentinel)
                goto wrongargs;
            sentinel = objv[pos + 1];
        } else {
            break;
        }
        pos += 2;
    }
    if (pos >= objc)
        goto wrongargs;

    PyObject *name = tcl_string(interp, objv[pos++]);
    if (!name)
        goto done;
    PyObject *dot = PyUnicode_FromString(".");
    PyObject *parts = dot ? PyUnicode_Split(name, dot, -1) : NULL;
    Py_XDECREF(dot);
    Py_DECREF(name);
    if (!parts)
        goto done;
    fn = PyImport_AddModule("__main__");
    Py_XINCREF(fn);
    for (Py_ssize_t i = 0; fn && i < PyList_GET_SIZE(parts); i++) {
        PyObject *part = PyList_GET_ITEM(parts, i);
        PyObject *next = PyObject_GetAttr(fn, part);
        Py_DECREF(fn);
        fn = next;
        if (!fn && PyErr_ExceptionMatches(PyExc_AttributeError)) {
            PyErr_Clear();
            if (PyList_GET_SIZE(parts) == 1) {
                fn = PyDict_GetItemWithError(PyEval_GetBuiltins(), part);
                Py_XINCREF(fn);
            }
            if (!fn && !PyErr_Occurred())
                PyErr_Format(PyExc_NameError, "name '%U' is not defined.", part);
        }
    }
    Py_DECREF(parts);
    if (!fn)
        goto done;

    args = PyTuple_New(objc - pos);
    if (!args)
        goto done;
    for (int i = pos; i < objc; i++) {
        PyObject *arg;
        if (tohil_TclObjIsNoneSentinel(objv[i], sentinel ? Tcl_GetString(sentinel) : NULL)) {
            arg = Py_None;
            Py_INCREF(arg);
        } else {
            arg = tcl_string(interp, objv[i]);
            if (!arg)
                goto done;
        }
        PyTuple_SET_ITEM(args, i - pos, arg);
    }
    result = PyObject_Call(fn, args, kwargs);
    if (result != NULL) {
        description = "error converting python object to tcl object";
        status = set_python_result(interp, result);
    }
    goto done;

wrongargs:
    Tcl_WrongNumArgs(interp, 1, objv, "?-kwlist list? ?-nonevalue word? func ?arg ...?");
done:
    Py_XDECREF(result);
    Py_XDECREF(args);
    Py_XDECREF(fn);
    Py_XDECREF(kwargs);
    if (PyErr_Occurred())
        return Tohil_ReturnExceptionToTcl(interp, prior, description);
    return tohil_tcl_return(interp, prior, status);
}

//
// implements tcl command tohil::import, to import a python module
//   into the python interpreter.
//
static int
TohilImport_Cmd(ClientData clientData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    const char *modname, *topmodname;
    PyObject *pMainModule, *pTopModule;
    int ret = -1;

    PyThreadState *prior = tohil_swap_subinterp(interp);

    if (objc != 2) {
        Tcl_WrongNumArgs(interp, 1, objv, "module");
        return tohil_tcl_return(interp, prior, TCL_ERROR);
    }

    modname = Tcl_GetString(objv[1]);

    /* Borrowed ref, do not decrement */
    pMainModule = PyImport_AddModule("__main__");
    if (pMainModule == NULL) {
        return Tohil_ReturnExceptionToTcl(interp, prior, "add module __main__ failed");
    }

    // We don't use PyImport_ImportModule so mod.submod works
    pTopModule = PyImport_ImportModuleEx(modname, NULL, NULL, NULL);
    if (pTopModule == NULL) {
        return Tohil_ReturnExceptionToTcl(interp, prior, "import module failed");
    }

    // attach tohil module to __main__
    topmodname = PyModule_GetName(pTopModule);
    if (topmodname != NULL) {
        ret = PyObject_SetAttrString(pMainModule, topmodname, pTopModule);
    }
    Py_DECREF(pTopModule);

    if (ret < 0) {
        return Tohil_ReturnExceptionToTcl(interp, prior, "while trying to import a module");
    }

    return tohil_tcl_return(interp, prior, TCL_OK);
}

// common routine for evaluating isolated expressions or sequences of statements
// from python
static int
TohilExecEvalPython(int startSymbol, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    PyThreadState *prior = tohil_swap_subinterp(interp);

    if (objc != 2) {
        Tcl_WrongNumArgs(interp, 1, objv, startSymbol == Py_eval_input ? "evalString" : "execString");
        return tohil_tcl_return(interp, prior, TCL_ERROR);
    }
    Tcl_DString ds;
    char *cmd = tohil_TclObjToUTF8DString(interp, objv[1], &ds);
    if (memchr(cmd, 0, Tcl_DStringLength(&ds))) {
        Tcl_DStringFree(&ds);
        return Tohil_ReturnTclError(interp, prior, "Python source contains a null byte");
    }
    if (startSymbol == Py_file_input) {
        if (tohil_UndentPython(interp, cmd) == TCL_ERROR) {
            Tcl_DStringFree(&ds);
            return tohil_tcl_return(interp, prior, TCL_ERROR);
        }
    }

    // evaluate the command according to the start symbol
    PyObject *main_module = PyImport_AddModule("__main__");
    PyObject *global_dict = main_module ? PyModule_GetDict(main_module) : NULL;
    PyObject *pyobj = global_dict ? PyRun_StringFlags(cmd, startSymbol, global_dict, global_dict, 0) : NULL;
    Tcl_DStringFree(&ds);

    if (pyobj == NULL) {
        return Tohil_ReturnExceptionToTcl(interp, prior, "while evaluating python code");
    }

    int status = set_python_result(interp, pyobj);
    Py_DECREF(pyobj);
    return tohil_tcl_return(interp, prior, status);
}

// evaluate using the Python grammar for isolated expressions
static int
TohilEval_Cmd(ClientData clientData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    return TohilExecEvalPython(Py_eval_input, interp, objc, objv);
}

// evaluate using the Python grammar for sequences of statements
static int
TohilExec_Cmd(ClientData clientData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    return TohilExecEvalPython(Py_file_input, interp, objc, objv);
}

//
// implements tcl-side tohil::interact command to launch the python
//   interpreter's interactive loop
//
static int
TohilInteract_Cmd(ClientData clientData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    PyThreadState *prior = tohil_swap_subinterp(interp);

    if (objc != 1) {
        Tcl_WrongNumArgs(interp, 1, objv, "");
        return tohil_tcl_return(interp, prior, TCL_ERROR);
    }

    int result = PyRun_InteractiveLoop(stdin, "stdin");
    if (result < 0) {
        return Tohil_ReturnExceptionToTcl(interp, prior, "interactive loop failure");
    }

    return tohil_tcl_return(interp, prior, TCL_OK);
}

/* Python library begins here */

//
//
// python tcl object "tclobj"
//
//

//
// return true if python object is a tclobj type
//
int
TohilTclObj_Check(PyObject *pyObj)
{
    return PyObject_TypeCheck(pyObj, &TohilTclObjType);
}

//
// create a new python tclobj object from a tclobj
//
static PyObject *
TohilTclObj_FromTclObj(Tcl_Interp *interp, Tcl_Obj *obj)
{
    TohilTclObj *self = (TohilTclObj *)TohilTclObjType.tp_alloc(&TohilTclObjType, 0);
    if (self != NULL) {
        self->interp = interp;
        self->owner = interp_owner(interp);
        self->tclobj = obj;
        self->to = NULL;
        self->tclvar = NULL;
        Tcl_IncrRefCount(obj);
    }
    return (PyObject *)self;
}

#ifdef UNUSED
static void
tohil_dict_dump(PyObject *pt)
{
    PyObject *repr = PyObject_Repr(pt);
    PyObject *str = PyUnicode_AsEncodedString(repr, "utf-8", "~E~");
    const char *bytes = PyBytes_AS_STRING(str);
    printf("dict_dump: %s\n", bytes);
}
#endif

// return true if toType is (probably) valid, else false
static int
tohil_check_toType(PyObject *toType)
{
    if (!toType || !PyCallable_Check(toType)) {
        PyErr_SetString(PyExc_TypeError, "to must be a type or callable");
        return 0;
    }
    return 1;
}

//
// create a new python tclobj object
//
// creates an empty object if no argument is given, but if an
// argument is provided, performs pyObjToTcl conversion on it
// and makes the new tclobj object point to that
//
static PyObject *
TohilTclObj_new(PyTypeObject *type, PyObject *args, PyObject *kwargs)
{
    PyObject *pDefault = NULL;
    PyObject *toType = NULL;
    PyObject *tVar = NULL;
    static char *kwlist[] = {"default", "to", "var", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|O$OO", kwlist, &pDefault, &toType, &tVar)) {
        return NULL;
    }

    // tohil_dict_dump(type);

    if (toType != NULL) {
        if (!tohil_check_toType(toType))
            return NULL;
    }

    // grab pointer to tcl interp
    PyObject *main_module = PyImport_AddModule("__main__");
    PyObject *cap = main_module ? PyObject_GetAttrString(main_module, TOHIL_TCL_INTERP_STASH_NAME) : NULL;
    if (!cap)
        return NULL;
    Tcl_Interp *interp = PyCapsule_GetPointer(cap, TCL_TCL_INTERP_CAPSULE_NAME);
    Py_DECREF(cap);
    if (!interp)
        return NULL;

    TohilTclObj *self = (TohilTclObj *)type->tp_alloc(type, 0);
    if (!self)
        return NULL;
    self->interp = interp;
    self->owner = interp_owner(interp);
    if (tVar) {
        self->tclvar = variable_name(interp, tVar);
        if (!self->tclvar)
            goto fail;
        if (pDefault && !Tcl_ObjGetVar2(interp, self->tclvar, NULL, 0)) {
            Tcl_Obj *obj = pyObjToTcl(interp, pDefault);
            if (!obj)
                goto fail;
            int rc = TohilTclObj_stuff_var(self, obj);
            release_obj(obj);
            if (rc < 0)
                goto fail;
        }
    } else {
        if (pDefault)
            self->tclobj = pyObjToTcl(interp, pDefault);
        else
            self->tclobj = retain_obj(PyType_IsSubtype(type, &TohilTclDictType) ? Tcl_NewDictObj() : Tcl_NewObj());
        if (!self->tclobj)
            goto fail;
    }
    Py_XINCREF(toType);
    self->to = toType;
    return (PyObject *)self;
fail:
    Py_DECREF(self);
    return NULL;
}

static int
TohilTclObj_traverse(TohilTclObj *self, visitproc visit, void *arg)
{
    Py_VISIT(self->to);
    Py_VISIT(self->owner);
    return 0;
}

static int
TohilTclObj_clear_refs(TohilTclObj *self)
{
    Py_CLEAR(self->to);
    return 0;
}

static void
TohilTclObj_dealloc(TohilTclObj *self)
{
    PyObject_GC_UnTrack(self);
    TohilTclObj_clear_refs(self);
    release_obj(self->tclobj);
    release_obj(self->tclvar);
    Py_XDECREF(self->owner);
    Py_TYPE(self)->tp_free((PyObject *)self);
}

//
// init function for python tclobj type
//
static int
TohilTclObj_init(TohilTclObj *self, PyObject *args, PyObject *kwds)
{
    return 0;
}

// get the tclobj pointer of a tohil tclobj object, regardless of
// whether it's directly got a tclobj (normal) or tied to a tcl
// variable (tclvar).  use this when you want to access the tclobj
// but you aren't planning to mutate it
static Tcl_Obj *
TohilTclObj_objptr(TohilTclObj *self)
{
    if (self->tclobj != NULL) {
        assert(self->tclvar == NULL);
        return self->tclobj;
    }

    Tcl_Obj *obj = Tcl_ObjGetVar2(self->interp, self->tclvar, NULL, TCL_LEAVE_ERR_MSG);
    if (obj == NULL) {
        tcl_error(self->interp, PyExc_RuntimeError);
        return NULL;
    }
    return obj;
}

static int
TohilTclObj_stuff_var(TohilTclObj *self, Tcl_Obj *obj)
{
    if (!Tcl_ObjSetVar2(self->interp, self->tclvar, NULL, obj, TCL_LEAVE_ERR_MSG)) {
        tcl_error(self->interp, PyExc_RuntimeError);
        return -1;
    }
    return 0;
}

// Borrow obj, including when it aliases the current value.
static int
TohilTclObj_stuff_objptr(TohilTclObj *self, Tcl_Obj *obj)
{
    if (self->tclvar)
        return TohilTclObj_stuff_var(self, obj);
    Tcl_Obj *old = self->tclobj;
    self->tclobj = retain_obj(obj);
    release_obj(old);
    return 0;
}

// Stage every edit in a private copy so failed Tcl operations cannot
// change the old value, including a variable watched by traces.
// Pair each successful begin_write with exactly one finish_write.
static Tcl_Obj *
begin_write(TohilTclObj *self)
{
    Tcl_Obj *obj = TohilTclObj_objptr(self);
    return obj ? retain_obj(Tcl_DuplicateObj(obj)) : NULL;
}

static int
finish_write(TohilTclObj *self, Tcl_Obj *obj, int status, PyObject *exception)
{
    int rc = 0;
    int staged = obj != self->tclobj;
    if (status != TCL_OK) {
        if (!PyErr_Occurred())
            tcl_error(self->interp, exception);
        rc = -1;
    } else if (staged) {
        rc = TohilTclObj_stuff_objptr(self, obj);
    }
    if (staged)
        release_obj(obj);
    return rc;
}

static PyObject *
TohilTclObj_str(TohilTclObj *self)
{
    Tcl_Obj *obj = TohilTclObj_objptr(self);
    return obj ? tcl_string(self->interp, obj) : NULL;
}

static PyObject *
TohilTclObj_repr(TohilTclObj *self)
{
    PyObject *value = TohilTclObj_str(self);
    if (!value)
        return NULL;
    PyObject *repr = PyUnicode_FromFormat("<%s: %R>", Py_TYPE(self)->tp_name, value);
    Py_DECREF(value);
    return repr;
}

static PyObject *
TohilTclObj_richcompare(TohilTclObj *self, PyObject *other, int op)
{
    Tcl_Obj *left = retain_obj(TohilTclObj_objptr(self));
    if (!left)
        return NULL;
    Tcl_Obj *right = pyObjToTcl(self->interp, other);
    if (!right) {
        release_obj(left);
        return NULL;
    }
    Tcl_Size n, m;
    const char *a = Tcl_GetStringFromObj(left, &n);
    const char *b = Tcl_GetStringFromObj(right, &m);
    int cmp = memcmp(a, b, n < m ? n : m);
    if (!cmp)
        cmp = (n > m) - (n < m);
    release_obj(left);
    release_obj(right);
    Py_RETURN_RICHCOMPARE(cmp, 0, op);
}

static PyObject *
TohilTclObj_clear(TohilTclObj *self, PyObject *Py_UNUSED(ignored))
{
    release_obj(self->tclvar);
    self->tclvar = NULL;
    release_obj(self->tclobj);
    self->tclobj = retain_obj(Tcl_NewObj());
    Py_CLEAR(self->to);
    Py_RETURN_NONE;
}

static PyObject *
TohilTclObj_as_dict(TohilTclObj *self, PyObject *Py_UNUSED(ignored))
{
    Tcl_Obj *obj = TohilTclObj_objptr(self);
    return obj ? tcl_list_to_python(self->interp, obj, (PyObject *)&PyDict_Type, 0) : NULL;
}

//
// tclobj.as_byte_array()
//
static PyObject *
TohilTclObj_as_byte_array(TohilTclObj *self, PyObject *Py_UNUSED(ignored))
{
    Tcl_Size size;
    Tcl_Obj *selfobj = TohilTclObj_objptr(self);
    if (selfobj == NULL)
        return NULL;
    unsigned char *byteArray = Tcl_GetByteArrayFromObj(selfobj, &size);
    return PyByteArray_FromStringAndSize((const char *)byteArray, size);
}

static int
replace_value(TohilTclObj *self, PyObject *value)
{
    Tcl_Obj *obj = pyObjToTcl(self->interp, value);
    if (!obj)
        return -1;
    int rc = TohilTclObj_stuff_objptr(self, obj);
    release_obj(obj);
    return rc;
}

static PyObject *
integer_value(Tcl_Interp *interp, Tcl_Obj *obj)
{
    Tcl_WideInt wide;
    // Tcl can accept an unsigned magnitude and wrap it into a signed
    // wide integer. Preserve large decimal integers before narrowing.
    Tcl_Size length;
    const char *s = Tcl_GetStringFromObj(obj, &length);
    if (length >= 19 && (s[0] == '-' || s[0] == '+' || (s[0] >= '1' && s[0] <= '9'))) {
        Tcl_Size i = s[0] == '-' || s[0] == '+';
        if (s[i] != '0') {
            while (i < length && s[i] >= '0' && s[i] <= '9')
                i++;
            if (i == length)
                return PyLong_FromString(s, NULL, 10);
        }
    }
    if (Tcl_GetWideIntFromObj(interp, obj, &wide) == TCL_OK)
        return PyLong_FromLongLong(wide);
    return NULL;
}

static PyObject *
increment_value(Tcl_Interp *interp, Tcl_Obj *obj, long increment)
{
    PyObject *number = integer_value(interp, obj);
    if (!number) {
        if (!PyErr_Occurred())
            tcl_error(interp, PyExc_TypeError);
        return NULL;
    }
    PyObject *step = PyLong_FromLong(increment);
    PyObject *sum = step ? PyNumber_Add(number, step) : NULL;
    Py_XDECREF(step);
    Py_DECREF(number);
    return sum;
}

static PyObject *
TohilTclObj_incr(TohilTclObj *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"incr", NULL};
    long increment = 1;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|l", kwlist, &increment))
        return NULL;
    Tcl_Obj *obj = TohilTclObj_objptr(self);
    if (!obj)
        return NULL;
    PyObject *sum = increment_value(self->interp, obj, increment);
    if (sum && replace_value(self, sum) < 0)
        Py_CLEAR(sum);
    return sum;
}

static PyObject *
TohilTclObj_getvar(TohilTclObj *self, PyObject *var)
{
    Tcl_Obj *name = variable_name(self->interp, var);
    if (!name)
        return NULL;
    Tcl_Obj *obj = retain_obj(Tcl_ObjGetVar2(self->interp, name, NULL, TCL_LEAVE_ERR_MSG));
    release_obj(name);
    if (!obj) {
        tcl_error(self->interp, PyExc_NameError);
        return NULL;
    }
    int rc = TohilTclObj_stuff_objptr(self, obj);
    release_obj(obj);
    if (rc < 0)
        return NULL;
    Py_RETURN_NONE;
}

static PyObject *
TohilTclObj_setvar(TohilTclObj *self, PyObject *var)
{
    Tcl_Obj *name = variable_name(self->interp, var);
    if (!name)
        return NULL;
    Tcl_Obj *obj = retain_obj(TohilTclObj_objptr(self));
    int ok = obj && Tcl_ObjSetVar2(self->interp, name, NULL, obj, TCL_LEAVE_ERR_MSG);
    release_obj(obj);
    release_obj(name);
    if (!ok) {
        if (!PyErr_Occurred())
            tcl_error(self->interp, PyExc_RuntimeError);
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *
TohilTclObj_set(TohilTclObj *self, PyObject *pyObject)
{
    if (replace_value(self, pyObject) < 0)
        return NULL;
    Py_RETURN_NONE;
}

static PyObject *
list_item(Tcl_Interp *interp, Tcl_Obj *list, Py_ssize_t index, PyObject *to)
{
    if (index < 0 || index > TCL_SIZE_MAX) {
        PyErr_SetString(PyExc_IndexError, "list index out of range");
        return NULL;
    }
    Tcl_Obj *item = NULL;
    if (Tcl_ListObjIndex(interp, list, (Tcl_Size)index, &item) != TCL_OK) {
        tcl_error(interp, PyExc_TypeError);
        return NULL;
    }
    if (!item) {
        PyErr_SetString(PyExc_IndexError, "list index out of range");
        return NULL;
    }
    // Tcl 9 abstract lists may synthesize a zero-count element.
    return tohil_python_return(interp, TCL_OK, to, item);
}

static PyObject *
TohilTclObj_lindex(TohilTclObj *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"index", "to", NULL};
    PyObject *to = NULL;
    Py_ssize_t index;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "n|$O", kwlist, &index, &to))
        return NULL;
    Tcl_Obj *list = TohilTclObj_objptr(self);
    return list ? list_item(self->interp, list, index, to ? to : self->to) : NULL;
}

static PyObject *
append_value(TohilTclObj *self, PyObject *value, int extend)
{
    Tcl_Obj *item = pyObjToTcl(self->interp, value);
    if (!item)
        return NULL;
    Tcl_Obj *list = begin_write(self);
    if (!list) {
        release_obj(item);
        return NULL;
    }
    int rc = extend ? Tcl_ListObjAppendList(self->interp, list, item)
                    : Tcl_ListObjAppendElement(self->interp, list, item);
    release_obj(item);
    if (finish_write(self, list, rc, PyExc_RuntimeError) < 0)
        return NULL;
    Py_RETURN_NONE;
}

static PyObject *
TohilTclObj_lappend(TohilTclObj *self, PyObject *value)
{
    return append_value(self, value, 0);
}

static PyObject *
TohilTclObj_lappend_list(TohilTclObj *self, PyObject *value)
{
    if (!TohilTclObj_Check(value) && !PyList_Check(value)) {
        PyErr_Format(PyExc_TypeError, "extend argument must be a tclobj or list, not %.200s", Py_TYPE(value)->tp_name);
        return NULL;
    }
    return append_value(self, value, 1);
}

//
// TohilTclObj_refcount - return the reference count of the
//   tclobj or tcldict's internal tcl object
//
static PyObject *
TohilTclObj_refcount(TohilTclObj *self, PyObject *Py_UNUSED(ignored))
{
    Tcl_Obj *obj = TohilTclObj_objptr(self);
    if (obj == NULL)
        return NULL;
    return PyLong_FromLong(obj->refCount);
}

//
// TohilTclObj_pyrefcount - return the python reference count of the
//   tclobj or tcldict object
//
static PyObject *
TohilTclObj_pyrefcount(TohilTclObj *self, PyObject *Py_UNUSED(ignored))
{
    return PyLong_FromLong(Py_REFCNT(self));
}

//
// TohilTclObj_type - return the internal tcl data type of
//   the corresponding tclobj/tcldict python type
//
//   this can use useful but it's not canonical - the type
//   may not have been set to anything if the string therein
//   hasn't been used as a list, dict, etc.
//
static PyObject *
TohilTclObj_type(TohilTclObj *self, PyObject *Py_UNUSED(ignored))
{
    Tcl_Obj *obj = TohilTclObj_objptr(self);
    if (obj == NULL)
        return NULL;
    const Tcl_ObjType *typePtr = obj->typePtr;
    if (typePtr == NULL) {
        Py_RETURN_NONE;
    }
    return Py_BuildValue("s", obj->typePtr->name);
}

static int
list_replace(TohilTclObj *self, Py_ssize_t index, PyObject *value, int insert)
{
    Tcl_Obj *item = pyObjToTcl(self->interp, value);
    if (!item)
        return -1;
    Tcl_Obj *list = begin_write(self);
    if (!list) {
        release_obj(item);
        return -1;
    }
    Tcl_Size count;
    int rc = Tcl_ListObjLength(self->interp, list, &count);
    if (rc == TCL_OK) {
        if (insert) {
            if (index < 0)
                index = index < -count ? 0 : index + count;
            if (index > count)
                index = count;
        } else if (index < 0 || index >= count) {
            PyErr_SetString(PyExc_IndexError, "list assignment index out of range");
            rc = TCL_ERROR;
        }
    }
    if (rc == TCL_OK)
        rc = Tcl_ListObjReplace(self->interp, list, (Tcl_Size)index, !insert, 1, &item);
    release_obj(item);
    return finish_write(self, list, rc, PyExc_TypeError);
}

static PyObject *
TohilTclObj_insert(TohilTclObj *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"i", "x", NULL};
    Py_ssize_t index;
    PyObject *value;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "nO", kwlist, &index, &value))
        return NULL;
    if (list_replace(self, index, value, 1) < 0)
        return NULL;
    Py_RETURN_NONE;
}

static int
TohilTclObj_ass_item(TohilTclObj *self, Py_ssize_t index, PyObject *value)
{
    if (!value) {
        PyErr_SetString(PyExc_TypeError, "item deletion is not supported");
        return -1;
    }
    return list_replace(self, index, value, 0);
}

static PyObject *
TohilTclObj_pop(TohilTclObj *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"i", "to", NULL};
    PyObject *index = NULL, *to = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|O$O", kwlist, &index, &to))
        return NULL;
    Py_ssize_t i = index ? PyNumber_AsSsize_t(index, PyExc_IndexError) : 0;
    if (PyErr_Occurred())
        return NULL;
    Tcl_Obj *list = begin_write(self);
    if (!list)
        return NULL;
    Tcl_Size count;
    Tcl_Obj *item = NULL;
    int rc = Tcl_ListObjLength(self->interp, list, &count);
    if (rc == TCL_OK) {
        if (!index)
            i = count - 1;
        if (i < 0 || i >= count) {
            PyErr_SetString(PyExc_IndexError, count ? "pop index out of range" : "pop from empty list");
            rc = TCL_ERROR;
        } else {
            rc = Tcl_ListObjIndex(self->interp, list, (Tcl_Size)i, &item);
            if (rc == TCL_OK && item) {
                retain_obj(item);
                rc = Tcl_ListObjReplace(self->interp, list, (Tcl_Size)i, 1, 0, NULL);
            } else {
                item = NULL;
                rc = TCL_ERROR;
            }
        }
    }
    PyObject *result = NULL;
    if (finish_write(self, list, rc, PyExc_TypeError) == 0)
        result = tohil_python_return(self->interp, TCL_OK, to ? to : self->to, item);
    release_obj(item);
    return result;
}

static PyObject *
TohilTclObj_item(TohilTclObj *self, Py_ssize_t index)
{
    Tcl_Obj *list = TohilTclObj_objptr(self);
    return list ? list_item(self->interp, list, index, self->to) : NULL;
}

//
// TohilTclObj_length - return the length of the tclobj, looking at it
//   as a tcl list.  returns -1 if string cannot be represented as
//   a list, or 0 or larger, representing the number of elements
//   in the list.
//
//
static Py_ssize_t
TohilTclObj_length(PyObject *object)
{
    TohilTclObj *self = (TohilTclObj *)object;
    Tcl_Size size = 0;
    Tcl_Obj *selfobj = TohilTclObj_objptr(self);
    if (selfobj == NULL)
        return -1;

    if (Tcl_ListObjLength(self->interp, selfobj, &size) == TCL_ERROR) {
        tcl_error(self->interp, PyExc_TypeError);
        return -1;
    }

    return size;
}

static PyObject *
TohilTclObj_concat(TohilTclObj *self, PyObject *item)
{
    Tcl_Obj *other = pyObjToTcl(self->interp, item);
    if (!other)
        return NULL;
    Tcl_Obj *obj = TohilTclObj_objptr(self);
    PyObject *result = NULL;
    if (obj) {
        Tcl_Obj *copy = retain_obj(Tcl_DuplicateObj(obj));
        Tcl_AppendObjToObj(copy, other);
        result = tcl_string(self->interp, copy);
        release_obj(copy);
    }
    release_obj(other);
    return result;
}

static PyObject *
TohilTclObj_inplace_concat(TohilTclObj *self, PyObject *item)
{
    Tcl_Obj *other = pyObjToTcl(self->interp, item);
    if (!other)
        return NULL;
    Tcl_Obj *obj = begin_write(self);
    if (!obj) {
        release_obj(other);
        return NULL;
    }
    Tcl_AppendObjToObj(obj, other);
    release_obj(other);
    if (finish_write(self, obj, TCL_OK, PyExc_RuntimeError) < 0)
        return NULL;
    Py_INCREF(self);
    return (PyObject *)self;
}

static PyObject *
TohilTclObj_subscript(TohilTclObj *self, PyObject *item)
{
    Py_ssize_t start, stop, step;
    int slice = PySlice_Check(item);
    if (slice) {
        if (PySlice_Unpack(item, &start, &stop, &step) < 0)
            return NULL;
    } else if (PyIndex_Check(item)) {
        start = PyNumber_AsSsize_t(item, PyExc_IndexError);
        if (PyErr_Occurred())
            return NULL;
    } else {
        PyErr_Format(PyExc_TypeError, "list indices must be integers or slices, not %.200s", Py_TYPE(item)->tp_name);
        return NULL;
    }
    Tcl_Obj *list = TohilTclObj_objptr(self);
    if (!list)
        return NULL;
    Tcl_Size size;
    if (Tcl_ListObjLength(self->interp, list, &size) != TCL_OK) {
        tcl_error(self->interp, PyExc_TypeError);
        return NULL;
    }
    if (!slice)
        return list_item(self->interp, list, start < 0 ? start + size : start, self->to);

    // Conversion callbacks may replace the wrapper or its converter.
    retain_obj(list);
    PyObject *to = self->to;
    Py_XINCREF(to);
    Py_ssize_t count = PySlice_AdjustIndices(size, &start, &stop, step);
    PyObject *result = PyList_New(count);
    for (Py_ssize_t i = 0; result && i < count; i++) {
        PyObject *value = list_item(self->interp, list, start, to);
        if (!value) {
            Py_CLEAR(result);
            break;
        }
        PyList_SET_ITEM(result, i, value);
        if (i + 1 < count)
            start += step;
    }
    Py_XDECREF(to);
    release_obj(list);
    return result;
}

// Iterators own a snapshot, independent of subsequent wrapper writes.
typedef struct {
    PyObject_HEAD
    Tcl_Interp *interp;
    Tcl_Obj *list;
    PyObject *owner;
    PyObject *to;
    Tcl_Size index;
    Tcl_Size length;
} TohilTclObj_IterObj;

static PyObject *
TohilTclObjIter(TohilTclObj *self)
{
    Tcl_Obj *list = TohilTclObj_objptr(self);
    if (!list)
        return NULL;
    Tcl_Size length;
    if (Tcl_ListObjLength(self->interp, list, &length) != TCL_OK) {
        tcl_error(self->interp, PyExc_TypeError);
        return NULL;
    }
    retain_obj(list);
    TohilTclObj_IterObj *it = PyObject_GC_New(TohilTclObj_IterObj, &TohilTclObj_IterType);
    if (!it) {
        release_obj(list);
        return NULL;
    }
    it->interp = self->interp;
    it->owner = interp_owner(self->interp);
    it->list = list;
    it->length = length;
    it->index = 0;
    it->to = self->to;
    Py_XINCREF(it->to);
    PyObject_GC_Track(it);
    return (PyObject *)it;
}

static int
list_iter_traverse(TohilTclObj_IterObj *it, visitproc visit, void *arg)
{
    Py_VISIT(it->to);
    Py_VISIT(it->owner);
    return 0;
}

static int
list_iter_clear(TohilTclObj_IterObj *it)
{
    release_obj(it->list);
    it->list = NULL;
    Py_CLEAR(it->to);
    Py_CLEAR(it->owner);
    return 0;
}

static PyObject *
TohilTclObj_iternext(TohilTclObj_IterObj *it)
{
    if (!it->list || it->index >= it->length) {
        list_iter_clear(it);
        return NULL;
    }
    return list_item(it->interp, it->list, it->index++, it->to);
}

static void
TohilTclObjIter_dealloc(TohilTclObj_IterObj *it)
{
    PyObject_GC_UnTrack(it);
    list_iter_clear(it);
    PyObject_GC_Del(it);
}

static PyTypeObject TohilTclObj_IterType = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "tohil_tclobj_iter",
    .tp_basicsize = sizeof(TohilTclObj_IterObj),
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = (traverseproc)list_iter_traverse,
    .tp_clear = (inquiry)list_iter_clear,
    .tp_doc = "tohil tclobj iterator type",
    .tp_dealloc = (destructor)TohilTclObjIter_dealloc,
    .tp_iter = PyObject_SelfIter,
    .tp_iternext = (iternextfunc)TohilTclObj_iternext,
};

//
// end of python tcl object "tclobj"
//
//

//
//
// start of tcldict iterator python datatype
//
//

typedef struct {
    PyObject_HEAD;
    int started;
    int done;
    PyObject *to;
    Tcl_Interp *interp;
    Tcl_Obj *dictObj;
    PyObject *owner;
    Tcl_DictSearch search;
} Tohil_TD_IterObj;

static int
dict_iter_traverse(Tohil_TD_IterObj *it, visitproc visit, void *arg)
{
    Py_VISIT(it->to);
    Py_VISIT(it->owner);
    return 0;
}

static int
dict_iter_clear(Tohil_TD_IterObj *it)
{
    if (it->started) {
        Tcl_DictObjDone(&it->search);
        it->started = 0;
    }
    it->done = 1;
    release_obj(it->dictObj);
    it->dictObj = NULL;
    Py_CLEAR(it->to);
    Py_CLEAR(it->owner);
    return 0;
}

enum td_itertype { Iter, Keys, Values, Items };

static PyObject *
Tohil_TD_multi_iternext(Tohil_TD_IterObj *self, enum td_itertype itertype)
{
    if (self->done)
        return NULL;
    Tcl_Obj *keyObj, *valueObj;
    int done;
    if (!self->started) {
        if (Tcl_DictObjFirst(self->interp, self->dictObj, &self->search, &keyObj, &valueObj, &done) != TCL_OK) {
            tcl_error(self->interp, PyExc_TypeError);
            dict_iter_clear(self);
            return NULL;
        }
        self->started = 1;
    } else {
        Tcl_DictObjNext(&self->search, &keyObj, &valueObj, &done);
    }
    if (done) {
        dict_iter_clear(self);
        return NULL;
    }
    if (itertype == Keys || (itertype == Iter && !self->to))
        return tcl_string(self->interp, keyObj);

    PyObject *key = itertype == Values ? NULL : tcl_string(self->interp, keyObj);
    if (!key && itertype != Values)
        return NULL;
    PyObject *value = self->to ? tohil_python_return(self->interp, TCL_OK, self->to, valueObj)
                               : tcl_string(self->interp, valueObj);
    if (!key)
        return value;
    PyObject *pair = value ? PyTuple_Pack(2, key, value) : NULL;
    Py_DECREF(key);
    Py_XDECREF(value);
    return pair;
}

static PyObject *
Tohil_TD_iternext(Tohil_TD_IterObj *self)
{
    return Tohil_TD_multi_iternext(self, Iter);
}

static PyObject *
Tohil_TD_keys_iternext(Tohil_TD_IterObj *self)
{
    return Tohil_TD_multi_iternext(self, Keys);
}

static PyObject *
Tohil_TD_values_iternext(Tohil_TD_IterObj *self)
{
    return Tohil_TD_multi_iternext(self, Values);
}

static PyObject *
Tohil_TD_items_iternext(Tohil_TD_IterObj *self)
{
    return Tohil_TD_multi_iternext(self, Items);
}

static void
TohilTclDictIter_dealloc(Tohil_TD_IterObj *it)
{
    PyObject_GC_UnTrack(it);
    dict_iter_clear(it);
    PyObject_GC_Del(it);
}

static PyTypeObject Tohil_TD_IterType = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "tohil.td_iter",
    .tp_basicsize = sizeof(Tohil_TD_IterObj),
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = (traverseproc)dict_iter_traverse,
    .tp_clear = (inquiry)dict_iter_clear,
    .tp_doc = "tohil TD iterator type",
    .tp_dealloc = (destructor)TohilTclDictIter_dealloc,
    .tp_iter = PyObject_SelfIter,
    .tp_iternext = (iternextfunc)Tohil_TD_iternext,

};

static PyTypeObject Tohil_TD_IterKeysType = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "tohil.td_keys",
    .tp_basicsize = sizeof(Tohil_TD_IterObj),
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = (traverseproc)dict_iter_traverse,
    .tp_clear = (inquiry)dict_iter_clear,
    .tp_doc = "tohil TD keys iterator object",
    .tp_dealloc = (destructor)TohilTclDictIter_dealloc,
    .tp_iter = PyObject_SelfIter,
    .tp_iternext = (iternextfunc)Tohil_TD_keys_iternext,

};

static PyTypeObject Tohil_TD_IterValuesType = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "tohil.td_values",
    .tp_basicsize = sizeof(Tohil_TD_IterObj),
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = (traverseproc)dict_iter_traverse,
    .tp_clear = (inquiry)dict_iter_clear,
    .tp_doc = "tohil TD values iterator object",
    .tp_dealloc = (destructor)TohilTclDictIter_dealloc,
    .tp_iter = PyObject_SelfIter,
    .tp_iternext = (iternextfunc)Tohil_TD_values_iternext,

};

static PyTypeObject Tohil_TD_IterItemsType = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "tohil.td_items",
    .tp_basicsize = sizeof(Tohil_TD_IterObj),
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = (traverseproc)dict_iter_traverse,
    .tp_clear = (inquiry)dict_iter_clear,
    .tp_doc = "tohil TD items iterator object",
    .tp_dealloc = (destructor)TohilTclDictIter_dealloc,
    .tp_iter = PyObject_SelfIter,
    .tp_iternext = (iternextfunc)Tohil_TD_items_iternext,

};

//
//
// end of tclobj td_iterator python datatype
//
//

//
// tclobj number methods
//

static int
tclobj_nb_bool(TohilTclObj *self)
{
    int intValue = 0;

    Tcl_Obj *selfobj = TohilTclObj_objptr(self);
    if (selfobj == NULL)
        return -1;

    if (Tcl_GetBooleanFromObj(self->interp, selfobj, &intValue) == TCL_ERROR) {
        tcl_error(self->interp, PyExc_TypeError);
        return -1;
    }
    return intValue;
}

static PyObject *
tclobj_nb_long(PyObject *p)
{
    TohilTclObj *self = (TohilTclObj *)p;
    Tcl_Obj *obj = TohilTclObj_objptr(self);
    if (!obj)
        return NULL;
    PyObject *number = integer_value(NULL, obj);
    if (number || PyErr_Occurred())
        return number;
    double d;
    if (Tcl_GetDoubleFromObj(self->interp, obj, &d) == TCL_OK)
        return PyLong_FromDouble(d);
    tcl_error(self->interp, PyExc_TypeError);
    return NULL;
}

static PyObject *
tclobj_nb_float(PyObject *p)
{
    TohilTclObj *self = (TohilTclObj *)p;
    Tcl_Obj *obj = TohilTclObj_objptr(self);
    if (!obj)
        return NULL;
    double d;
    if (Tcl_GetDoubleFromObj(self->interp, obj, &d) == TCL_OK)
        return PyFloat_FromDouble(d);
    tcl_error(self->interp, PyExc_TypeError);
    return NULL;
}

// Use Tcl's number syntax and Python's arithmetic. In particular, avoid
// C signed overflow, invalid shifts and truncating division for divmod.
static PyObject *
numeric_operand(PyObject *value, int allow_concat)
{
    if (PyLong_Check(value) || PyFloat_Check(value)) {
        Py_INCREF(value);
        return value;
    }
    if (!TohilTclObj_Check(value))
        Py_RETURN_NOTIMPLEMENTED;
    TohilTclObj *self = (TohilTclObj *)value;
    Tcl_Obj *obj = TohilTclObj_objptr(self);
    if (!obj)
        return NULL;
    PyObject *n = integer_value(NULL, obj);
    if (n || PyErr_Occurred())
        return n;
    double d;
    if (Tcl_GetDoubleFromObj(allow_concat ? NULL : self->interp, obj, &d) == TCL_OK)
        return PyFloat_FromDouble(d);
    if (allow_concat)
        Py_RETURN_NOTIMPLEMENTED;
    tcl_error(self->interp, PyExc_TypeError);
    return NULL;
}

static PyObject *
tclobj_nb_unaryop(PyObject *v, unaryfunc operation)
{
    PyObject *value = numeric_operand(v, 0);
    if (!value || value == Py_NotImplemented)
        return value;
    PyObject *result = operation(value);
    Py_DECREF(value);
    return result;
}

static PyObject *
tclobj_nb_binop(PyObject *v, PyObject *w, binaryfunc operation)
{
    PyObject *left = numeric_operand(v, operation == PyNumber_Add);
    if (!left || left == Py_NotImplemented)
        return left;
    PyObject *right = numeric_operand(w, operation == PyNumber_Add);
    if (!right || right == Py_NotImplemented) {
        Py_DECREF(left);
        return right;
    }
    PyObject *result = operation(left, right);
    Py_DECREF(left);
    Py_DECREF(right);
    return result;
}

static PyObject *
tclobj_nb_inplace_binop(PyObject *v, PyObject *w, binaryfunc operation)
{
    PyObject *result = tclobj_nb_binop(v, w, operation);
    if (!result || result == Py_NotImplemented)
        return result;
    int rc = replace_value((TohilTclObj *)v, result);
    Py_DECREF(result);
    if (rc < 0)
        return NULL;
    Py_INCREF(v);
    return v;
}

static PyObject *
tclobj_nb_negative(PyObject *v)
{
    return tclobj_nb_unaryop(v, PyNumber_Negative);
}

static PyObject *
tclobj_nb_positive(PyObject *v)
{
    return tclobj_nb_unaryop(v, PyNumber_Positive);
}

static PyObject *
tclobj_nb_absolute(PyObject *v)
{
    return tclobj_nb_unaryop(v, PyNumber_Absolute);
}

static PyObject *
tclobj_nb_invert(PyObject *v)
{
    return tclobj_nb_unaryop(v, PyNumber_Invert);
}

static PyObject *
tclobj_nb_add(PyObject *v, PyObject *w)
{
    return tclobj_nb_binop(v, w, PyNumber_Add);
}

static PyObject *
tclobj_nb_inplace_add(PyObject *v, PyObject *w)
{
    return tclobj_nb_inplace_binop(v, w, PyNumber_Add);
}

static PyObject *
tclobj_nb_subtract(PyObject *v, PyObject *w)
{
    return tclobj_nb_binop(v, w, PyNumber_Subtract);
}

static PyObject *
tclobj_nb_inplace_subtract(PyObject *v, PyObject *w)
{
    return tclobj_nb_inplace_binop(v, w, PyNumber_Subtract);
}

static PyObject *
tclobj_nb_multiply(PyObject *v, PyObject *w)
{
    return tclobj_nb_binop(v, w, PyNumber_Multiply);
}

static PyObject *
tclobj_nb_inplace_multiply(PyObject *v, PyObject *w)
{
    return tclobj_nb_inplace_binop(v, w, PyNumber_Multiply);
}

static PyObject *
tclobj_nb_true_divide(PyObject *v, PyObject *w)
{
    return tclobj_nb_binop(v, w, PyNumber_TrueDivide);
}

static PyObject *
tclobj_nb_inplace_true_divide(PyObject *v, PyObject *w)
{
    return tclobj_nb_inplace_binop(v, w, PyNumber_TrueDivide);
}

static PyObject *
tclobj_nb_floor_divide(PyObject *v, PyObject *w)
{
    return tclobj_nb_binop(v, w, PyNumber_FloorDivide);
}

static PyObject *
tclobj_nb_inplace_floor_divide(PyObject *v, PyObject *w)
{
    return tclobj_nb_inplace_binop(v, w, PyNumber_FloorDivide);
}

static PyObject *
tclobj_nb_remainder(PyObject *v, PyObject *w)
{
    return tclobj_nb_binop(v, w, PyNumber_Remainder);
}

static PyObject *
tclobj_nb_inplace_remainder(PyObject *v, PyObject *w)
{
    return tclobj_nb_inplace_binop(v, w, PyNumber_Remainder);
}

static PyObject *
tclobj_nb_divmod(PyObject *v, PyObject *w)
{
    return tclobj_nb_binop(v, w, PyNumber_Divmod);
}

static PyObject *
tclobj_nb_and(PyObject *v, PyObject *w)
{
    return tclobj_nb_binop(v, w, PyNumber_And);
}

static PyObject *
tclobj_nb_inplace_and(PyObject *v, PyObject *w)
{
    return tclobj_nb_inplace_binop(v, w, PyNumber_And);
}

static PyObject *
tclobj_nb_or(PyObject *v, PyObject *w)
{
    return tclobj_nb_binop(v, w, PyNumber_Or);
}

static PyObject *
tclobj_nb_inplace_or(PyObject *v, PyObject *w)
{
    return tclobj_nb_inplace_binop(v, w, PyNumber_Or);
}

static PyObject *
tclobj_nb_xor(PyObject *v, PyObject *w)
{
    return tclobj_nb_binop(v, w, PyNumber_Xor);
}

static PyObject *
tclobj_nb_inplace_xor(PyObject *v, PyObject *w)
{
    return tclobj_nb_inplace_binop(v, w, PyNumber_Xor);
}

static PyObject *
tclobj_nb_lshift(PyObject *v, PyObject *w)
{
    return tclobj_nb_binop(v, w, PyNumber_Lshift);
}

static PyObject *
tclobj_nb_inplace_lshift(PyObject *v, PyObject *w)
{
    return tclobj_nb_inplace_binop(v, w, PyNumber_Lshift);
}

static PyObject *
tclobj_nb_rshift(PyObject *v, PyObject *w)
{
    return tclobj_nb_binop(v, w, PyNumber_Rshift);
}

static PyObject *
tclobj_nb_inplace_rshift(PyObject *v, PyObject *w)
{
    return tclobj_nb_inplace_binop(v, w, PyNumber_Rshift);
}

static PyNumberMethods tclobj_as_number = {
    .nb_bool = (inquiry)tclobj_nb_bool,
    .nb_int = tclobj_nb_long,
    .nb_index = tclobj_nb_long,
    .nb_float = tclobj_nb_float,
    .nb_add = tclobj_nb_add,
    .nb_subtract = tclobj_nb_subtract,
    .nb_multiply = tclobj_nb_multiply,
    .nb_true_divide = tclobj_nb_true_divide,
    .nb_floor_divide = tclobj_nb_floor_divide,
    .nb_remainder = tclobj_nb_remainder,
    .nb_divmod = tclobj_nb_divmod,
    .nb_and = tclobj_nb_and,
    .nb_or = tclobj_nb_or,
    .nb_xor = tclobj_nb_xor,
    .nb_lshift = tclobj_nb_lshift,
    .nb_rshift = tclobj_nb_rshift,
    .nb_negative = (unaryfunc)tclobj_nb_negative,
    .nb_positive = (unaryfunc)tclobj_nb_positive,
    .nb_absolute = (unaryfunc)tclobj_nb_absolute,
    .nb_invert = (unaryfunc)tclobj_nb_invert,

    .nb_inplace_add = tclobj_nb_inplace_add,
    .nb_inplace_subtract = tclobj_nb_inplace_subtract,
    .nb_inplace_multiply = tclobj_nb_inplace_multiply,
    .nb_inplace_remainder = tclobj_nb_inplace_remainder,
    .nb_inplace_lshift = tclobj_nb_inplace_lshift,
    .nb_inplace_rshift = tclobj_nb_inplace_rshift,
    .nb_inplace_and = tclobj_nb_inplace_and,
    .nb_inplace_or = tclobj_nb_inplace_or,
    .nb_inplace_xor = tclobj_nb_inplace_xor,
    .nb_inplace_true_divide = tclobj_nb_inplace_true_divide,
    .nb_inplace_floor_divide = tclobj_nb_inplace_floor_divide,
};

//
// TohilTclObj_getto - get "to" value, settable attribute for what
//   type to convert tclobjs and tcldicts to
//
static PyObject *
TohilTclObj_getto(TohilTclObj *self, void *closure)
{
    if (self->to == NULL) {
        Py_RETURN_NONE;
    }
    Py_INCREF(self->to);
    return (PyObject *)self->to;
}

//
// TohilTclObj_getto - get "to" value, attribute for what
//   type to convert tclobjs and tcldicts to
//
static int
TohilTclObj_setto(TohilTclObj *self, PyObject *toType, void *closure)
{
    if (!tohil_check_toType(toType))
        return -1;

    PyObject *tmp = self->to;
    self->to = toType;
    Py_INCREF(toType);
    Py_XDECREF(tmp);
    return 0;
}

static PyGetSetDef TohilTclObj_getsetters[] = {
    {"to", (getter)TohilTclObj_getto, (setter)TohilTclObj_setto, "python type to default returns to", NULL},
    {"_refcount", (getter)TohilTclObj_refcount, NULL, "reference count of the embedded tcl object", NULL},
    {"_pyrefcount", (getter)TohilTclObj_pyrefcount, NULL, "python reference count of the tcl object", NULL},
    {"_tcltype", (getter)TohilTclObj_type, NULL, "internal tcl data type of the tcl object", NULL},
    {NULL}};

static PyMappingMethods TohilTclObj_as_mapping = {(lenfunc)TohilTclObj_length, (binaryfunc)TohilTclObj_subscript, NULL};

static PySequenceMethods TohilTclObj_as_sequence = {
    .sq_length = (lenfunc)TohilTclObj_length,
    .sq_concat = (binaryfunc)TohilTclObj_concat,
    // .sq_repeat = (ssizeargfunc)tclobj_repeat,
    .sq_item = (ssizeargfunc)TohilTclObj_item,
    .sq_ass_item = (ssizeobjargproc)TohilTclObj_ass_item,
    // .sq_contains = (objobjproc)list_contains,
    .sq_inplace_concat = (binaryfunc)TohilTclObj_inplace_concat,
    //.sq_inplace_repeat = (ssizeargfunc)list_inplace_repeat,
};

PyDoc_STRVAR(pop__doc__, "Remove and return item at index (default last).\n\nRaises IndexError if list is empty or index is out of range.");

static PyMethodDef TohilTclObj_methods[] = {
    {"__getitem__", (PyCFunction)TohilTclObj_subscript, METH_O | METH_COEXIST, "x.__getitem__(y) <==> x[y]"},
    {"clear", (PyCFunction)TohilTclObj_clear, METH_NOARGS, "empty the tclobj"},
    {"as_dict", (PyCFunction)TohilTclObj_as_dict, METH_NOARGS, "return tclobj as dict"},
    {"as_byte_array", (PyCFunction)TohilTclObj_as_byte_array, METH_NOARGS, "return tclobj as a byte array"},
    {"incr", (PyCFunction)TohilTclObj_incr, METH_VARARGS | METH_KEYWORDS, "increment tclobj as int"},
    {"getvar", (PyCFunction)TohilTclObj_getvar, METH_O, "set tclobj to tcl var or array element"},
    {"setvar", (PyCFunction)TohilTclObj_setvar, METH_O, "set tcl var or array element to tclobj's tcl object"},
    {"set", (PyCFunction)TohilTclObj_set, METH_O, "set tclobj from some python object"},
    {"lindex", (PyCFunction)TohilTclObj_lindex, METH_VARARGS | METH_KEYWORDS, "get value from tclobj as tcl list"},
    {"append", (PyCFunction)TohilTclObj_lappend, METH_O, "lappend (list-append) something to tclobj"},
    {"extend", (PyCFunction)TohilTclObj_lappend_list, METH_O, "lappend another tclobj or a python list of stuff to tclobj"},
    {"pop", (PyCFunction)TohilTclObj_pop, METH_VARARGS | METH_KEYWORDS, pop__doc__},
    {"insert", (PyCFunction)TohilTclObj_insert, METH_VARARGS | METH_KEYWORDS, "Insert object before index."},
    {NULL} // sentinel
};

static PyTypeObject TohilTclObjType = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "tohil.tclobj",
    .tp_doc = "Tcl Object",
    .tp_basicsize = sizeof(TohilTclObj),
    .tp_itemsize = 0,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = (traverseproc)TohilTclObj_traverse,
    .tp_clear = (inquiry)TohilTclObj_clear_refs,
    .tp_free = PyObject_GC_Del,
    .tp_new = TohilTclObj_new,
    .tp_init = (initproc)TohilTclObj_init,
    .tp_dealloc = (destructor)TohilTclObj_dealloc,
    .tp_methods = TohilTclObj_methods,
    .tp_str = (reprfunc)TohilTclObj_str,
    .tp_iter = (getiterfunc)TohilTclObjIter,
    .tp_as_sequence = &TohilTclObj_as_sequence,
    .tp_as_mapping = &TohilTclObj_as_mapping,
    .tp_repr = (reprfunc)TohilTclObj_repr,
    .tp_richcompare = (richcmpfunc)TohilTclObj_richcompare,
    .tp_getset = TohilTclObj_getsetters,
    .tp_as_number = &tclobj_as_number,
};

//
// end of tclobj python datatype
//

//
// start of tcldict python datatype
//

// the object's python data structure is the same as tclobj
// so we can reuse that to the max.  we're going to have different
// iterators and stuff for dicts

//
// return true if python object is a tclobj type
//
int
TohilTclDict_Check(PyObject *pyObj)
{
    return PyObject_TypeCheck(pyObj, &TohilTclDictType);
}

//
// create a new python tcldict object from any Tcl_Obj
//
static PyObject *
TohilTclDict_FromTclObj(Tcl_Interp *interp, Tcl_Obj *obj)
{
    TohilTclObj *self = (TohilTclObj *)TohilTclDictType.tp_alloc(&TohilTclDictType, 0);
    if (self != NULL) {
        self->interp = interp;
        self->owner = interp_owner(interp);
        self->tclobj = obj;
        Tcl_IncrRefCount(obj);
        self->tclvar = NULL;
    }
    return (PyObject *)self;
}

// Convert all keys before looking up the dictionary. Key conversion may
// execute Python and modify the source list or the bound variable.
static void
release_vector(Tcl_Obj **items, Tcl_Size count)
{
    for (Tcl_Size i = 0; i < count; i++)
        release_obj(items[i]);
    PyMem_Free(items);
}

static Tcl_Obj **
object_vector(Tcl_Interp *interp, PyObject *tuple, Tcl_Size *count)
{
    Py_ssize_t n = PyTuple_GET_SIZE(tuple);
    if (!n || n > TCL_SIZE_MAX) {
        if (!n)
            PyErr_SetString(PyExc_ValueError, "dictionary key path cannot be empty");
        else
            PyErr_SetString(PyExc_OverflowError, "too many Tcl arguments");
        return NULL;
    }
    Tcl_Obj **items = PyMem_New(Tcl_Obj *, n);
    if (!items) {
        PyErr_NoMemory();
        return NULL;
    }
    *count = (Tcl_Size)n;
    for (Tcl_Size i = 0; i < *count; i++) {
        items[i] = pyObjToTcl(interp, PyTuple_GET_ITEM(tuple, i));
        if (!items[i]) {
            release_vector(items, i);
            return NULL;
        }
    }
    return items;
}

static Tcl_Obj **
dict_keys(Tcl_Interp *interp, PyObject *keys, Tcl_Size *count)
{
    PyObject *tuple = PyList_Check(keys) ? PyList_AsTuple(keys) : PyTuple_Pack(1, keys);
    if (!tuple)
        return NULL;
    Tcl_Obj **items = object_vector(interp, tuple, count);
    Py_DECREF(tuple);
    return items;
}

// Return a borrowed value. NULL without an exception means a missing key.
static Tcl_Obj *
TohilTclDict_td_locate(TohilTclObj *self, PyObject *keys)
{
    Tcl_Size count;
    Tcl_Obj **items = dict_keys(self->interp, keys, &count);
    if (!items)
        return NULL;
    Tcl_Obj *obj = TohilTclObj_objptr(self);
    for (Tcl_Size i = 0; obj && i < count; i++) {
        Tcl_Obj *next = NULL;
        if (Tcl_DictObjGet(self->interp, obj, items[i], &next) != TCL_OK) {
            tcl_error(self->interp, PyExc_TypeError);
            obj = NULL;
            break;
        }
        obj = next;
    }
    release_vector(items, count);
    return obj;
}

//
// td_get(key) - do a dict get on the tcl object
//
static PyObject *
TohilTclDict_td_get(TohilTclObj *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"key", "to", "default", NULL};
    PyObject *keys = NULL;
    PyObject *to = NULL;
    PyObject *pDefault = NULL;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|$OO", kwlist, &keys, &to, &pDefault)) {
        return NULL;
    }

    Tcl_Obj *valueObj = TohilTclDict_td_locate(self, keys);
    if (valueObj == NULL) {
        if (PyErr_Occurred())
            return NULL;
        if (pDefault != NULL) {
            if (to == NULL) {
                // not there but they provided a default,
                // give them their default
                Py_INCREF(pDefault);
                return pDefault;
            } else {
                return convert_python_value(self->interp, pDefault, to);
            }
        } else {
            // not there, no default.  it's an error.
            // this is clean and the way python does it.
            PyErr_SetObject(PyExc_KeyError, keys);
            return NULL;
        }
    }

    if (to == NULL && self->to != NULL)
        to = self->to;

    return tohil_python_return(self->interp, TCL_OK, to, valueObj);
}

//
// TohilTclDict_subscript - return the value of an element in
//   the tcl dict.  value may itself be a sub-dictionary.
//
//   key can be a list of keys in which case the tcl dict is
//   treated as a hierarchy of dicts.
//
static PyObject *
TohilTclDict_subscript(TohilTclObj *self, PyObject *keys)
{
    // printf("TohilTclDict_subscript\n");
    Tcl_Obj *valueObj = TohilTclDict_td_locate(self, keys);
    if (valueObj == NULL) {
        if (!PyErr_Occurred())
            PyErr_SetObject(PyExc_KeyError, keys);
        return NULL;
    }

    return tohil_python_return(self->interp, TCL_OK, self->to, valueObj);
}

static int
TohilTclDict_setitem(TohilTclObj *self, PyObject *keys, PyObject *pValue)
{
    Tcl_Size count;
    Tcl_Obj **items = dict_keys(self->interp, keys, &count);
    if (!items)
        return -1;
    Tcl_Obj *value = pValue ? pyObjToTcl(self->interp, pValue) : NULL;
    Tcl_Obj *dict = pValue && !value ? NULL : begin_write(self);
    int rc = -1;
    if (dict) {
        int status;
        if (count == 1) {
            status = value ? Tcl_DictObjPut(self->interp, dict, items[0], value)
                           : Tcl_DictObjRemove(self->interp, dict, items[0]);
        } else {
            status = value ? Tcl_DictObjPutKeyList(self->interp, dict, count, items, value)
                           : Tcl_DictObjRemoveKeyList(self->interp, dict, count, items);
        }
        PyObject *error = count == 1 ? PyExc_TypeError : (value ? PyExc_RuntimeError : PyExc_KeyError);
        rc = finish_write(self, dict, status, error);
    }
    release_obj(value);
    release_vector(items, count);
    return rc;
}

//
// tclobj.td_set(key, value) - do a dict set on the tcl object.
//   if key is a python list, td_set operates on a nested hierarchy
//   of dictionaries.
//
static PyObject *
TohilTclDict_td_set(TohilTclObj *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"key", "value", NULL};
    PyObject *keys = NULL;
    PyObject *pValue = NULL;

    // remember, "O" sets our pointer to the object without incrementing its reference count
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO|$", kwlist, &keys, &pValue)) {
        return NULL;
    }

    if (TohilTclDict_setitem(self, keys, pValue) < 0) {
        return NULL;
    }

    Py_RETURN_NONE;
}

//
// TohilTclDict_ass_sub() - if a python key object and python value
//   object are present, set in the tcl dict for the key, the value.
//
//   the key may be a list in which case the dictionary is a hierarchy
//   of dictionaries.
//
//   if the value is NULL then deletes the item.
//
static int
TohilTclDict_ass_sub(TohilTclObj *self, PyObject *key, PyObject *val)
{
    return TohilTclDict_setitem(self, key, val);
}

//
// TohilTclDict_length() - return the dict size of a python tcldict's
//   tcl object or set a python error and return -1 if something went wrong.
//
static Py_ssize_t
TohilTclDict_length(TohilTclObj *self)
{
    Tcl_Size length;
    Tcl_Obj *selfobj = TohilTclObj_objptr(self);
    if (selfobj == NULL)
        return -1;

    if (Tcl_DictObjSize(self->interp, selfobj, &length) == TCL_OK) {
        return length;
    }
    PyErr_SetString(PyExc_TypeError, "tclobj contents cannot be converted into a td");
    return -1;
}


//
// TohilTclDictIter_new() - returns a tcldict iterator object that can
//   iterate over a tcldict.
//
static PyObject *
TohilTclDictIter_new(TohilTclObj *self, PyTypeObject *itertype)
{
    Tcl_Obj *selfobj = TohilTclObj_objptr(self);
    if (selfobj == NULL)
        return NULL;

    // printf("TohilTclDictIter\n");
    // we don't need size but we use this to make tclobj is or can be a dict
    Tcl_Size size = 0;
    if (Tcl_DictObjSize(self->interp, selfobj, &size) == TCL_ERROR) {
        PyErr_Format(PyExc_TypeError, "tclobj contents cannot be converted into a td");
        return NULL;
    }

    retain_obj(selfobj);
    Tohil_TD_IterObj *pIter = PyObject_GC_New(Tohil_TD_IterObj, itertype);
    if (!pIter) {
        release_obj(selfobj);
        return NULL;
    }
    pIter->owner = interp_owner(self->interp);

    pIter->interp = self->interp;
    pIter->started = 0;
    pIter->done = 0;
    pIter->to = self->to;
    Py_XINCREF(pIter->to);

    memset((void *)&pIter->search, 0, sizeof(Tcl_DictSearch));

    pIter->dictObj = selfobj;
    PyObject_GC_Track(pIter);
    return (PyObject *)pIter;
}

//
// TohilTclDictIter() - returns a tcldict iterator object that can
//   iterate over a tcldict.
//
static PyObject *
TohilTclDictIter(TohilTclObj *self)
{
    return TohilTclDictIter_new(self, &Tohil_TD_IterType);
}

static PyObject *
TohilTclDict_keys_new(TohilTclObj *self, PyObject *Py_UNUSED(ignored))
{
    return TohilTclDictIter_new(self, &Tohil_TD_IterKeysType);
}

static PyObject *
TohilTclDict_values_new(TohilTclObj *self, PyObject *Py_UNUSED(ignored))
{
    return TohilTclDictIter_new(self, &Tohil_TD_IterValuesType);
}

static PyObject *
TohilTclDict_items_new(TohilTclObj *self, PyObject *Py_UNUSED(ignored))
{
    return TohilTclDictIter_new(self, &Tohil_TD_IterItemsType);
}

//
// TohilTclDict_Contains - return 0 if key or keys is not
//   contained in tcldict, 1 if it is, or -1 if there was
//   an error.
//
static int
TohilTclDict_Contains(PyObject *self, PyObject *keys)
{
    // printf("TohilTclDict_Contains\n");
    Tcl_Obj *valueObj = TohilTclDict_td_locate((TohilTclObj *)self, keys);
    if (valueObj == NULL) {
        if (PyErr_Occurred() != NULL) {
            return -1;
        }
        return 0;
    }
    return 1;
}

static PyMappingMethods TohilTclDict_as_mapping = {(lenfunc)TohilTclDict_length, (binaryfunc)TohilTclDict_subscript,
                                                   (objobjargproc)TohilTclDict_ass_sub};

static PySequenceMethods TohilTclDict_as_sequence = {
    .sq_contains = TohilTclDict_Contains,
};

PyDoc_STRVAR(keys__doc__, "D.keys() -> a set-like object providing a view on D's keys");
PyDoc_STRVAR(items__doc__, "D.items() -> a set-like object providing a view on D's items");
PyDoc_STRVAR(values__doc__, "D.values() -> an object providing a view on D's values");

static PyMethodDef TohilTclDict_methods[] = {
    {"__getitem__", (PyCFunction)(void (*)(void))TohilTclDict_subscript, METH_O | METH_COEXIST, "x.__getitem__(y) <==> x[y]"},
    {"get", (PyCFunction)TohilTclDict_td_get, METH_VARARGS | METH_KEYWORDS, "get from tcl dict"},


    {"keys", (PyCFunction)TohilTclDict_keys_new, METH_NOARGS, keys__doc__},
    {"items", (PyCFunction)TohilTclDict_items_new, METH_NOARGS, items__doc__},
    {"values", (PyCFunction)TohilTclDict_values_new, METH_NOARGS, values__doc__},
    {"td_set", (PyCFunction)TohilTclDict_td_set, METH_VARARGS | METH_KEYWORDS, "set item in tcl dict"},
    {"getvar", (PyCFunction)TohilTclObj_getvar, METH_O, "set tclobj to tcl var or array element"},
    {"setvar", (PyCFunction)TohilTclObj_setvar, METH_O, "set tcl var or array element to tclobj's tcl object"},
    {"set", (PyCFunction)TohilTclObj_set, METH_O, "set tclobj from some python object"},
    {"clear", (PyCFunction)TohilTclObj_clear, METH_NOARGS, "remove all items from the tcl dict"},
    {NULL} // sentinel
};

// NB need to change tp_itr, to_as_squence, to_as_mapping to do dict stuff

static PyTypeObject TohilTclDictType = {
    PyVarObject_HEAD_INIT(NULL, 0)
        // .tp_base = &TohilTclObjType, NB - len() breaks when we inherit
        .tp_name = "tohil.tcldict",
    .tp_doc = "Tcl TD tcldict Object",
    .tp_basicsize = sizeof(TohilTclObj),
    .tp_itemsize = 0,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = (traverseproc)TohilTclObj_traverse,
    .tp_clear = (inquiry)TohilTclObj_clear_refs,
    .tp_free = PyObject_GC_Del,
    .tp_new = TohilTclObj_new,
    .tp_init = (initproc)TohilTclObj_init,
    .tp_dealloc = (destructor)TohilTclObj_dealloc,
    .tp_methods = TohilTclDict_methods,
    .tp_str = (reprfunc)TohilTclObj_str,
    .tp_iter = (getiterfunc)TohilTclDictIter,
    .tp_as_mapping = &TohilTclDict_as_mapping,
    .tp_as_sequence = &TohilTclDict_as_sequence,
    .tp_repr = (reprfunc)TohilTclObj_repr,
    .tp_richcompare = (richcmpfunc)TohilTclObj_richcompare,
    .tp_getset = TohilTclObj_getsetters,
};

//
//
// end of tcldict python datatype
//
//

// Borrow resultObj and to for the duration of the conversion. A converter
// may reenter Tcl, replace the interpreter result, or mutate its wrapper.
static PyObject *
python_value(Tcl_Interp *interp, PyObject *to, Tcl_Obj *obj)
{
    if (!to || to == (PyObject *)&TohilTclObjType)
        return TohilTclObj_FromTclObj(interp, obj);
    if (to == (PyObject *)&TohilTclDictType)
        return TohilTclDict_FromTclObj(interp, obj);
    if (to == (PyObject *)&PyUnicode_Type)
        return tcl_string(interp, obj);
    if (to == (PyObject *)&PyLong_Type) {
        PyObject *value = integer_value(interp, obj);
        if (!value && !PyErr_Occurred())
            tcl_error(interp, PyExc_ValueError);
        return value;
    }
    if (to == (PyObject *)&PyBool_Type) {
        int b;
        if (Tcl_GetBooleanFromObj(interp, obj, &b) == TCL_OK)
            return PyBool_FromLong(b);
        tcl_error(interp, PyExc_ValueError);
        return NULL;
    }
    if (to == (PyObject *)&PyFloat_Type) {
        double d;
        if (Tcl_GetDoubleFromObj(interp, obj, &d) == TCL_OK)
            return PyFloat_FromDouble(d);
        tcl_error(interp, PyExc_ValueError);
        return NULL;
    }
    if (to == (PyObject *)&PyList_Type || to == (PyObject *)&PyTuple_Type ||
        to == (PyObject *)&PyDict_Type || to == (PyObject *)&PySet_Type)
        return tcl_list_to_python(interp, obj, to, 0);
    if (!tohil_check_toType(to))
        return NULL;
    PyObject *wrapper = TohilTclObj_FromTclObj(interp, obj);
    if (!wrapper)
        return NULL;
    PyObject *result = PyObject_CallFunctionObjArgs(to, wrapper, NULL);
    Py_DECREF(wrapper);
    return result;
}

static void
raise_tcl_error(Tcl_Interp *interp, Tcl_Obj *obj)
{
    Tcl_Obj *options = retain_obj(Tcl_GetReturnOptions(interp, TCL_ERROR));
    Tcl_Obj *key = retain_obj(Tcl_NewStringObj("-errorstack", -1));
    Tcl_DictObjRemove(NULL, options, key);
    release_obj(key);
    PyObject *dict = TohilTclDict_FromTclObj(interp, options);
    release_obj(options);
    if (!dict)
        return;
    PyObject *message = tcl_string(interp, obj);
    PyObject *args = message ? PyTuple_Pack(2, message, dict) : NULL;
    Py_XDECREF(message);
    Py_DECREF(dict);
    if (!args)
        return;
    PyObject *module = PyImport_AddModule("tohil"); // borrowed
    PyObject *type = module ? PyObject_GetAttrString(module, "TclError") : NULL;
    if (type) {
        PyErr_SetObject(type, args);
        Py_DECREF(type);
    }
    Py_DECREF(args);
}

static PyObject *
tohil_python_return(Tcl_Interp *interp, int status, PyObject *to, Tcl_Obj *obj)
{
    retain_obj(obj);
    Py_XINCREF(to);
    PyObject *result = NULL;
    if (status == TCL_ERROR)
        raise_tcl_error(interp, obj);
    else
        result = python_value(interp, to, obj);
    Py_XDECREF(to);
    release_obj(obj);
    return result;
}

//
// tohil.eval command for python to eval code in the tcl interpreter
//
static PyObject *
tohil_eval(PyObject *m, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"tcl_code", "to", NULL};
    PyObject *to = NULL;
    char *utf8Code = NULL;
    Tcl_Interp *interp = tohilstate(m)->interp;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "s|$O", kwlist, &utf8Code, &to))
        return NULL;

    // TODO modify the above PyArg_ParseTupleAndKeywords to return a length?
    Tcl_DString ds;
    char *tclCode = tohil_UTF8ToTclDString(interp, utf8Code, -1, &ds);
    int result = Tcl_Eval(interp, tclCode);
    Tcl_DStringFree(&ds);
    Tcl_Obj *resultObj = Tcl_GetObjResult(interp);

    return tohil_python_return(interp, result, to, resultObj);
}

//
// tohil.expr command for python to evaluate expressions using the tcl interpreter
//
static PyObject *
tohil_expr(PyObject *m, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"expression", "to", NULL};
    PyObject *expression, *to = NULL;
    Tcl_Interp *interp = tohilstate(m)->interp;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "U|$O", kwlist, &expression, &to))
        return NULL;
    Tcl_Obj *input = python_string(interp, expression);
    if (!input)
        return NULL;
    Tcl_Obj *value = NULL;
    int status = Tcl_ExprObj(interp, input, &value);
    release_obj(input);
    if (status != TCL_OK) {
        tcl_error(interp, PyExc_RuntimeError);
        return NULL;
    }
    PyObject *result = tohil_python_return(interp, TCL_OK, to, value);
    release_obj(value); // Tcl_ExprObj hands the caller one reference
    return result;
}

//
// tohil.convert command for python to pass a python object through
// to a tcl object and then convert it to a to= destination type
//
static PyObject *
tohil_convert(PyObject *m, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"pyobject", "to", NULL};
    PyObject *pyInputObject = NULL;
    PyObject *to = NULL;
    Tcl_Interp *interp = tohilstate(m)->interp;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|$O", kwlist, &pyInputObject, &to))
        return NULL;

    return convert_python_value(interp, pyInputObject, to);
}

//
// tohil.getvar - from python get the contents of a variable
//
static PyObject *
tohil_getvar(PyObject *m, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"var", "to", "default", NULL};
    PyObject *var, *to = NULL, *fallback = NULL;
    Tcl_Interp *interp = tohilstate(m)->interp;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "U|$OO", kwlist, &var, &to, &fallback))
        return NULL;
    Tcl_Obj *name = variable_name(interp, var);
    if (!name)
        return NULL;
    Tcl_Obj *obj = Tcl_ObjGetVar2(interp, name, NULL, fallback ? 0 : TCL_LEAVE_ERR_MSG);
    release_obj(name);
    if (obj)
        return tohil_python_return(interp, TCL_OK, to, obj);
    if (!fallback) {
        tcl_error(interp, PyExc_NameError);
        return NULL;
    }
    if (to)
        return convert_python_value(interp, fallback, to);
    Py_INCREF(fallback);
    return fallback;
}

//
// tohil.exists - from python see if a variable or array element exists in tcl
//
static PyObject *
tohil_exists(PyObject *m, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"var", NULL};
    PyObject *var;
    Tcl_Interp *interp = tohilstate(m)->interp;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "U", kwlist, &var))
        return NULL;
    Tcl_Obj *name = variable_name(interp, var);
    if (!name)
        return NULL;
    int exists = Tcl_ObjGetVar2(interp, name, NULL, 0) != NULL;
    release_obj(name);
    return PyBool_FromLong(exists);
}

//
// tohil.setvar - set a variable or array element in tcl from python
//
static int
set_variable(Tcl_Interp *interp, Tcl_Obj *name, PyObject *value)
{
    Tcl_Obj *obj = pyObjToTcl(interp, value);
    if (!obj)
        return -1;
    int ok = Tcl_ObjSetVar2(interp, name, NULL, obj, TCL_LEAVE_ERR_MSG) != NULL;
    release_obj(obj);
    if (!ok)
        tcl_error(interp, PyExc_RuntimeError);
    return ok ? 0 : -1;
}

static PyObject *
tohil_setvar(PyObject *m, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"var", "value", NULL};
    PyObject *var, *value;
    Tcl_Interp *interp = tohilstate(m)->interp;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "UO", kwlist, &var, &value))
        return NULL;
    Tcl_Obj *name = variable_name(interp, var);
    if (!name)
        return NULL;
    int rc = set_variable(interp, name, value);
    release_obj(name);
    if (rc < 0)
        return NULL;
    Py_RETURN_NONE;
}

//
// tohil.incr - incr a variable or array element in tcl from python
//
static PyObject *
tohil_incr(PyObject *m, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"var", "incr", NULL};
    PyObject *var;
    long increment = 1;
    Tcl_Interp *interp = tohilstate(m)->interp;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "U|l", kwlist, &var, &increment))
        return NULL;
    Tcl_Obj *name = variable_name(interp, var);
    if (!name)
        return NULL;
    Tcl_Obj *obj = Tcl_ObjGetVar2(interp, name, NULL, 0);
    PyObject *sum = obj ? increment_value(interp, obj, increment) : PyLong_FromLong(increment);
    if (sum && set_variable(interp, name, sum) < 0)
        Py_CLEAR(sum);
    release_obj(name);
    return sum;
}

// tohil.unset - from python unset a variable or array element in the tcl
//   interpreter.  it is not an error if the variable or element doesn't
//   exist.  if passed the name of an array with no subscripted element,
//   the entire array is deleted
static PyObject *
tohil_unset(PyObject *m, PyObject *args, PyObject *kwargs)
{
    Py_ssize_t objc = PyTuple_GET_SIZE(args);
    Tcl_Interp *interp = tohilstate(m)->interp;
    for (Py_ssize_t i = 0; i < objc; i++) {
        Tcl_Obj *name = variable_name(interp, PyTuple_GET_ITEM(args, i));
        if (!name)
            return NULL;
        Tcl_UnsetVar(interp, Tcl_GetString(name), 0);
        release_obj(name);
    }

    Py_RETURN_NONE;
}

//
// tohil.subst - perform tcl "subst" substitution on the passed string,
// evaluating square-bracketed stuff and expanding $-prefaced variables,
// without evaluating the ultimate result, like eval would
//
static PyObject *
tohil_subst(PyObject *m, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"string", "to", NULL};
    PyObject *string, *to = NULL;
    Tcl_Interp *interp = tohilstate(m)->interp;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "U|$O", kwlist, &string, &to))
        return NULL;
    Tcl_Obj *input = python_string(interp, string);
    if (!input)
        return NULL;
    Tcl_Obj *obj = Tcl_SubstObj(interp, input, TCL_SUBST_ALL);
    PyObject *result = NULL;
    if (obj)
        result = tohil_python_return(interp, TCL_OK, to, obj);
    else
        tcl_error(interp, PyExc_RuntimeError);
    release_obj(input);
    return result;
}

//
// tohil.call function for python that's like the tohil::call in tcl, something
// that lets you explicitly specify a tcl command and its arguments and lets
// you avoid passing everything through eval.  here it is.
//
static PyObject *
tohil_call(PyObject *m, PyObject *args, PyObject *kwargs)
{
    Tcl_Interp *interp = tohilstate(m)->interp;
    // Historically call accepts and ignores keywords other than "to".
    PyObject *to = kwargs ? PyDict_GetItemString(kwargs, "to") : NULL;
    if (PyTuple_GET_SIZE(args) == 0) {
        Tcl_ResetResult(interp);
        return tohil_python_return(interp, TCL_OK, to, Tcl_GetObjResult(interp));
    }
    Tcl_Size objc;
    Tcl_Obj **objv = object_vector(interp, args, &objc);
    if (!objv)
        return NULL;
    int status = Tcl_EvalObjv(interp, objc, objv, 0);
    PyObject *result = tohil_python_return(interp, status, to, Tcl_GetObjResult(interp));
    release_vector(objv, objc);
    return result;
}

//
// tohil.result - return the tcl interpreter result object
//
static PyObject *
tohil_result(PyObject *m, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"to", NULL};
    PyObject *to = NULL;
    Tcl_Interp *interp = tohilstate(m)->interp;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|$O", kwlist, &to)) {
        return NULL;
    }
    Tcl_Obj *obj = Tcl_GetObjResult(interp);
    assert(obj != NULL); // i don't think this can ever be null

    return tohil_python_return(interp, TCL_OK, to, obj);
}

/* Client data struct */
typedef struct {
    PyObject *func;
    PyThreadState *owner;
} PythonCmd_ClientData;

static void
PythonCmdDelete(ClientData clientData)
{
    PythonCmd_ClientData *data = (PythonCmd_ClientData *)clientData;
    PyThreadState *prior = PyThreadState_Swap(data->owner);
    Py_DECREF(data->func);
    PyMem_Free(data);
    tohil_restore_subinterp(prior);
}

/* This is the Tcl command that acts as a wrapper for Python
 * function or method.
 */
static int
PythonCmd(ClientData clientData, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    PythonCmd_ClientData *data = (PythonCmd_ClientData *)clientData;
    PyObject *args, *res;
    int i;

    PyThreadState *prior = tohil_swap_subinterp(interp);

    /* Create argument tuple (objv1, ..., objvN) */
    if (!(args = PyTuple_New(objc - 1)))
        return tohil_tcl_return(interp, prior, TCL_ERROR);

    for (i = 0; i < (objc - 1); i++) {
        PyObject *s = tcl_string(interp, objv[i + 1]);
        if (!s) {
            Py_DECREF(args);
            return tohil_tcl_return(interp, prior, TCL_ERROR);
        }
        PyTuple_SET_ITEM(args, i, s);
    }

    // A callback can delete or replace its own command.
    PyObject *func = data->func;
    Py_INCREF(func);
    res = PyObject_Call(func, args, NULL);
    Py_DECREF(func);
    Py_DECREF(args);

    if (res == NULL)
        return Tohil_ReturnExceptionToTcl(interp, prior, "error in python object call");

    int status = set_python_result(interp, res);
    Py_DECREF(res);
    return tohil_tcl_return(interp, prior, status);
}

static PyObject *
tohil_register_callback(PyObject *m, PyObject *args, PyObject *kwargs)
{
    // Accepts a Python callable that will be invoked when the Tcl command with
    // the specificed name is executed.
    Tcl_Interp *interp = tohilstate(m)->interp;
    PythonCmd_ClientData *data;
    static char *kwlist[] = {"name", "callback", NULL};
    PyObject *callback = NULL;
    char *name = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "sO", kwlist, &name, &callback)) {
        return NULL;
    }
    if (!PyCallable_Check(callback)) {
        PyErr_SetString(PyExc_RuntimeError, "callback argument is not callable");
        return NULL;
    }

    Tcl_DString ds;
    char *tcl_name = tohil_UTF8ToTclDString(interp, name, -1, &ds);
    data = PyMem_NEW(PythonCmd_ClientData, 1);
    if (!data) {
        Tcl_DStringFree(&ds);
        return PyErr_NoMemory();
    }
    Py_INCREF(callback);
    data->func = callback;
    data->owner = PyThreadState_Get();
    Tcl_Command token = Tcl_CreateObjCommand(interp, tcl_name, PythonCmd, (ClientData)data, PythonCmdDelete);
    Tcl_DStringFree(&ds);
    if (!token) {
        PythonCmdDelete(data);
        tcl_error(interp, PyExc_RuntimeError);
        return NULL;
    }
    Py_RETURN_NONE;
}

//
// python C extension structure defining functions
//
// these are the tohil.* ones like tohil.eval, tohil.call, etc
//
static PyMethodDef TohilMethods[] = {
    {"eval", (PyCFunction)tohil_eval, METH_VARARGS | METH_KEYWORDS, "Evaluate tcl code"},
    {"getvar", (PyCFunction)tohil_getvar, METH_VARARGS | METH_KEYWORDS, "get vars and array elements from the tcl interpreter"},
    {"setvar", (PyCFunction)tohil_setvar, METH_VARARGS | METH_KEYWORDS, "set vars and array elements in the tcl interpreter"},
    {"exists", (PyCFunction)tohil_exists, METH_VARARGS | METH_KEYWORDS, "check whether vars and array elements exist in the tcl interpreter"},
    {"unset", (PyCFunction)tohil_unset, METH_VARARGS, "unset variables, array elements, or arrays from the tcl interpreter"},
    {"incr", (PyCFunction)tohil_incr, METH_VARARGS | METH_KEYWORDS, "increment vars and array elements in the tcl interpreter"},
    {"subst", (PyCFunction)tohil_subst, METH_VARARGS | METH_KEYWORDS, "perform Tcl command, variable and backslash substitutions on a string"},
    {"expr", (PyCFunction)tohil_expr, METH_VARARGS | METH_KEYWORDS, "evaluate Tcl expression"},
    {"convert", (PyCFunction)tohil_convert, METH_VARARGS | METH_KEYWORDS,
     "convert python to tcl object then to whatever to= says or string and return"},
    {"call", (PyCFunction)tohil_call, METH_VARARGS | METH_KEYWORDS, "invoke a tcl command with arguments"},
    {"result", (PyCFunction)tohil_result, METH_VARARGS | METH_KEYWORDS, "return the tcl interpreter result object"},
    {"register_callback", (PyCFunction)tohil_register_callback, METH_VARARGS | METH_KEYWORDS,
     "Register a Python callable so it can be called directly from Tcl as a command"},
    {NULL, NULL, 0, NULL} /* Sentinel */
};

static struct PyModuleDef_Slot tohil_slots[] = {
    {Py_mod_exec, tohil_mod_exec},
    {0, NULL},
};

static void
tohil_mod_free(void *module)
{
    TohilModuleState *state = tohilstate((PyObject *)module);
    if (state)
        Py_CLEAR(state->owner);
}

static struct PyModuleDef TohilModule = {
    PyModuleDef_HEAD_INIT,
    // this comment helps clang-format
    .m_name = "tohil",
    .m_doc = "A module to permit interop with Tcl",
    .m_size = sizeof(TohilModuleState),
    .m_methods = TohilMethods,
    .m_slots = tohil_slots,
    .m_free = tohil_mod_free,
};

/* Shared initialisation begins here */

//
// this is the entry point called when the tcl interpreter loads the tohil shared library
//
// tcl will only call it once per interpreter
//
// NB BUG after package forget, package require doesn't work
//
int
Tohil_Init(Tcl_Interp *interp)
{
    PyThreadState *prior = NULL;
    // printf("Tohil_Init\n");

    if (Tcl_InitStubs(interp, TCL_VERSION, 0) == NULL)
        return TCL_ERROR;

    if (Tcl_PkgRequire(interp, "Tcl", TCL_VERSION, 0) == NULL)
        return TCL_ERROR;

    // if (Tcl_PkgProvide(interp, "tohil", PACKAGE_VERSION) != TCL_OK)
    //    return TCL_ERROR;

    // if (Tcl_CreateNamespace(interp, "::tohil", NULL, NULL) == NULL)
    //    return TCL_ERROR;
    Tcl_CreateNamespace(interp, "::tohil", NULL, NULL);

    // if i haven't been told python is up, tcl is the parent,
    // and we need to initialize the python interpreter and
    // our python module
    if (!Py_IsInitialized()) {
        // figure out argv0; it will help the python interpreter hopefully find
        // a path to the right python run-time libraries.
        PyStatus status;
        PyConfig config;

        PyConfig_InitPythonConfig(&config);

        const char *argv0 = Tcl_GetNameOfExecutable();
        if (argv0 != NULL) {
            status = PyConfig_SetBytesString(&config, &config.program_name, argv0);
            if (PyStatus_Exception(status)) {
                PyConfig_Clear(&config);
                Tcl_SetResult(interp, "Failed to set program name using PyConfig", TCL_STATIC);
                return TCL_ERROR;
            }
        }

        // NB without this ugly hack then on linux if tcl starts
        // python then python gets errors loading C shared libraries
        // such as "import sqlite3", where loading the shared library
        // causes a complaint about undefined symbols trying to access
        // python stuff
        char *python_lib = "libpython" PYTHON_VERSION ".so";
        if (dlopen(python_lib, RTLD_GLOBAL | RTLD_LAZY) == NULL) {
            // fprintf(stderr, "load %s failed\n", python_lib);
        }

        // set other configurations as needed, e.g., isolated, quiet, etc.
        // config.isolated = 1;

        // since tcl is the parent,
        // ask python not to register signal handlers.
        config.install_signal_handlers = 0;

        status = Py_InitializeFromConfig(&config);
        PyConfig_Clear(&config);
        if (PyStatus_Exception(status)) {

            Tcl_SetResult(interp, "Python initialization failed using PyConfig", TCL_STATIC);
            return TCL_ERROR;
        }

        // printf("Tohil_Init: initialized python from scratch, setting subinterp to main thread state\n");
        prior = tohil_setup_subinterp(interp, TclParent);
    } else {
        // python already initialized
        if (!tohil_subinterp_is_set(interp)) {
            // printf("Tohil_Init: python is there already and tcl interpreter %p doesn't have a subinterp set, making a subinterpreter\n", interp);
            prior = tohil_setup_subinterp(interp, TclChild);
            if (!prior)
                return return_python_error(interp, NULL, "unable to create Python subinterpreter", 1);
        }
    }

    // stash the Tcl interpreter pointer so the python side can find it later
    PyObject *main_module = PyImport_AddModule("__main__");
    PyObject *pCap = main_module ? PyCapsule_New(interp, TCL_TCL_INTERP_CAPSULE_NAME, NULL) : NULL;
    if (!pCap || PyObject_SetAttrString(main_module, TOHIL_TCL_INTERP_STASH_NAME, pCap) < 0) {
        Py_XDECREF(pCap);
        return return_python_error(interp, prior, "unable to save Tcl interpreter", 1);
    }
    Py_DECREF(pCap);

    PyObject *m = PyImport_ImportModule("tohil");
    if (!m)
        return return_python_error(interp, prior, "unable to import tohil module to python interpreter", 1);
    int rc = PyObject_SetAttrString(main_module, "tohil", m);
    Py_DECREF(m);
    if (rc < 0)
        return return_python_error(interp, prior, "unable to attach tohil to __main__", 1);

    // there's no more python stuff in this routine so we can
    // restore the python thread state to the caller's interp
    tohil_restore_subinterp(prior);

    // define tohil C commands that extend the Tcl interpreter
    if (Tcl_CreateObjCommand(interp, "::tohil::eval", (Tcl_ObjCmdProc *)TohilEval_Cmd, (ClientData)NULL, (Tcl_CmdDeleteProc *)NULL) == NULL)
        return TCL_ERROR;

    if (Tcl_CreateObjCommand(interp, "::tohil::exec", (Tcl_ObjCmdProc *)TohilExec_Cmd, (ClientData)NULL, (Tcl_CmdDeleteProc *)NULL) == NULL)
        return TCL_ERROR;

    if (Tcl_CreateObjCommand(interp, "::tohil::call", (Tcl_ObjCmdProc *)TohilCall_Cmd, (ClientData)NULL, (Tcl_CmdDeleteProc *)NULL) == NULL)
        return TCL_ERROR;

    if (Tcl_CreateObjCommand(interp, "::tohil::import", (Tcl_ObjCmdProc *)TohilImport_Cmd, (ClientData)NULL, (Tcl_CmdDeleteProc *)NULL) == NULL)
        return TCL_ERROR;

    if (Tcl_CreateObjCommand(interp, "::tohil::interact", (Tcl_ObjCmdProc *)TohilInteract_Cmd, (ClientData)NULL, (Tcl_CmdDeleteProc *)NULL) == NULL)
        return TCL_ERROR;

    return TCL_OK;
}

int
Tohil_Unload(Tcl_Interp *interp, int flags)
{
    // Deletion callbacks remain installed for the interpreter's lifetime.
    // Unloading their library or finalizing a host Python runtime here
    // would leave the surviving interpreter with invalid callbacks.
    if (interp)
        Tcl_SetObjResult(interp, Tcl_NewStringObj("cannot unload tohil from a live interpreter", -1));
    return TCL_ERROR;
}

//
// populate the tohil module (multiphase-init)
//
// PyInit__tohil creates the python module.  once a python interpreter
// or subinterpreter imports it, this gets called to populate it.
//
static int
tohil_mod_exec(PyObject *m)
{
    Tcl_Interp *interp = NULL;
    int created = 0;

    // if Tcl is the parent, it will have stashed an opaque
    // pointer to the Tcl interpreter in __main__'s dictionary.
    //
    // if there isn't such a pointer there, Python is the parent,
    // and we'll need to create initialize the Tcl interpreter.
    //
    PyObject *main_module = PyImport_AddModule("__main__");
    if (!main_module)
        return -1;
    PyObject *pCap = PyObject_GetAttrString(main_module, TOHIL_TCL_INTERP_STASH_NAME);
    if (pCap == NULL) {
        // stashed attribute doesn't exist.
        // tcl interp hasn't been set up.
        // python is the parent.
        // create and initialize the tcl interpreter.
        if (!PyErr_ExceptionMatches(PyExc_AttributeError))
            return -1;
        PyErr_Clear();
        interp = Tcl_CreateInterp();
        created = 1;

        if (Tcl_Init(interp) != TCL_OK) {
            PyErr_SetString(PyExc_RuntimeError, "Tcl interpreter initialization failed");
            goto fail;
        }

        // since python is the parent, the python subinterpreter
        // isn't really a subinterpreter
        // printf("tohil_mod_exec: i created tcl interp %p, setting subinterp to main thread i hope %p\n", interp, PyThreadState_Get());
        tohil_setup_subinterp(interp, PythonParent);

        // do a "package require tohil" here, not just a Tohil_Init,
        // as we need tohil's tcl package's tcl file(s) loaded,
        // not just the C extension part.
        if (Tcl_Eval(interp, "package require -exact tohil " PACKAGE_VERSION) == TCL_ERROR) {
            tcl_error(interp, PyExc_RuntimeError);
            goto fail;
        }
    } else {
        // python interpreter-containing attribute exists, get the interpreter
        interp = PyCapsule_GetPointer(pCap, TCL_TCL_INTERP_CAPSULE_NAME);
        Py_DECREF(pCap);
    }
    if (!interp)
        goto fail;
    static PyTypeObject *types[] = {&TohilTclObjType, &TohilTclDictType};
    Tcl_SetAssocData(interp, TOHIL_ASSOC_TYPES, NULL, types);
    tohilstate(m)->interp = interp;

    // set the near-standard dunder version for our module (tohil._tohil)
    // to the package version passed to the compiler command line by
    // the build tools
    if (PyModule_AddStringConstant(m, "__version__", PACKAGE_VERSION) < 0)
        goto fail;

    // add our tclobj type to python
    Py_INCREF(&TohilTclObjType);
    if (PyModule_AddObject(m, "tclobj", (PyObject *)&TohilTclObjType) < 0) {
        Py_DECREF(&TohilTclObjType);
        goto fail;
    }

    // add our tcldict type to python
    Py_INCREF(&TohilTclDictType);
    if (PyModule_AddObject(m, "tcldict", (PyObject *)&TohilTclDictType) < 0) {
        Py_DECREF(&TohilTclDictType);
        goto fail;
    }

    pCap = PyObject_GetAttrString(main_module, TOHIL_TCL_INTERP_STASH_NAME);
    if (!pCap)
        goto fail;
    if (PyObject_SetAttrString(m, TOHIL_TCL_INTERP_STASH_NAME, pCap) < 0) {
        Py_DECREF(pCap);
        goto fail;
    }
    if (created) {
        if (PyCapsule_SetContext(pCap, Tcl_GetCurrentThread()) < 0 ||
            PyCapsule_SetDestructor(pCap, delete_python_interp) < 0) {
            Py_DECREF(pCap);
            goto fail;
        }
        Tcl_SetAssocData(interp, TOHIL_ASSOC_OWNER, NULL, pCap);
    }
    tohilstate(m)->owner = pCap;
    return 0;

fail:
    if (created) {
        PyObject *type, *value, *tb;
        PyErr_Fetch(&type, &value, &tb);
        if (PyObject_DelAttrString(main_module, TOHIL_TCL_INTERP_STASH_NAME) < 0)
            PyErr_Clear();
        Tcl_DeleteInterp(interp);
        PyErr_Restore(type, value, tb);
    }
    return -1;
}

//
// this is the entrypoint for when python loads us as a shared library
// note the double underscore, we are _tohil, not tohil, actually tohil._tohil.
// that helps us be able to load other tohil python stuff that's needed, like
// the handle_exception function, before we trigger a load of the shared library,
// by importing from it, see pysrc/tohil/__init__.py
//
PyMODINIT_FUNC
PyInit__tohil(void)
{
    // turn up the tclobj python type
    if (PyType_Ready(&TohilTclObjType) < 0)
        return NULL;

    // turn up the tcldict iterator type
    if (PyType_Ready(&TohilTclObj_IterType) < 0)
        return NULL;

    // turn up the tcldict iterator type
    if (PyType_Ready(&Tohil_TD_IterType) < 0)
        return NULL;

    // turn up the tcldict keys, items and values iterator types
    if (PyType_Ready(&Tohil_TD_IterKeysType) < 0)
        return NULL;

    if (PyType_Ready(&Tohil_TD_IterItemsType) < 0)
        return NULL;

    if (PyType_Ready(&Tohil_TD_IterValuesType) < 0)
        return NULL;

    if (PyType_Ready(&TohilTclDictType) < 0)
        return NULL;

    // create the python module
    PyObject *m = PyModuleDef_Init(&TohilModule);
    if (m == NULL)
        return NULL;

    return m;
}

// vim: set ts=4 sw=4 sts=4 et :
