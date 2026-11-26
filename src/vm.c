#include <stdarg.h>
#include <string.h>

#include "common.h"
#include "debug.h"
#include "object.h"
#include "memory.h"
#include "vm.h"
#include "compiler.h"

VM vm;

static Value peek(int distance);

static void resetStack() {
  vm.openUpvalues = NULL;
  vm.stackTop = vm.stack;
  vm.frameCount = 0;
}

static void runtimeError(const char* format, ...) {
  va_list args;
  va_start(args, format);
  vfprintf(stderr, format, args);
  va_end(args);
  fputs("\n", stderr);

  for (int i = vm.frameCount - 1; i >= 0; i--) {
    CallFrame* frame = &vm.frames[i];
    ObjFunction* function = frame->closure->function;
    size_t instruction = frame->ip - function->chunk.code - 1;
    int line = getLine(&frame->closure->function->chunk.lines, instruction);
    fprintf(stderr, "[line %d] in ", line);
    if (function->name == NULL) {
      fprintf(stderr, "script\n");
    } else {
      fprintf(stderr, "%s()\n", function->name->chars);
    }
  }

  resetStack();
}

void initStack() {
  vm.stackCapacity = 0;
  vm.stack = NULL;
  vm.stackTop = NULL;
  push(NIL_VAL);
  pop();
}

void initVM() {
  initStack();
  initTable(&vm.strings);
  initValueArray(&vm.globals);
  initTable(&vm.globalIndices);
  vm.initString = NULL;
  vm.openUpvalues = NULL;
  vm.objects = NULL;
  vm.frameCount = 0;
  vm.grayCount = 0;
  vm.bytesAllocated = 0;
  vm.nextGC = 1024 * 1024;
  vm.grayCapacity = 0;
  vm.grayStack = NULL;

  vm.initString = copyString("init", 4);
}

void freeVM() {
  freeObjects();
  freeTable(&vm.strings);
  freeValueArray(&vm.globals);
  freeTable(&vm.globalIndices);
}

void push(Value value) {
  if (vm.stackCapacity == 0 || vm.stackCapacity < vm.stackTop - vm.stack + 1) {
    int index = 0;
    if (vm.stack != NULL) index = vm.stackTop - vm.stack;
    int oldCapacity = vm.stackCapacity;
    vm.stackCapacity = GROW_CAPACITY(oldCapacity > 0 ? oldCapacity : STACK_MAX / 2);
    vm.stack = GROW_ARRAY(Value, vm.stack, oldCapacity, vm.stackCapacity);
    vm.stackTop = vm.stack + index;
  }
  *vm.stackTop = value;
  vm.stackTop++;
}

Value pop() {
  vm.stackTop--;
  return *vm.stackTop;
}

static bool isFalsey(Value value) {
  return IS_NIL(value) || (IS_BOOL(value) && !AS_BOOL(value));
}

static void concatenate() {
  ObjString* b = AS_STRING(peek(0));
  ObjString* a = AS_STRING(peek(1));

  int length = a->length + b->length;
  ObjString* string = allocateString(length, 0);
  memcpy(string->chars, a->chars, a->length);
  memcpy(string->chars + a->length, b->chars, b->length);
  string->chars[length] = '\0';
  uint32_t hash = hashString(string->chars, length);
  string->hash = hash;
  ObjString* interned = tableFindString(&vm.strings, string->chars, length, hash);
  pop();
  pop();
  if (interned != NULL) {
    FREE(ObjString, string);
    push(OBJ_VAL(interned));
  } else {
    push(OBJ_VAL(string));
    tableSet(&vm.strings, OBJ_VAL(string), NIL_VAL);
  }
}

static Value peek(int distance) {
  return vm.stackTop[-1 - distance];
}

static bool call(ObjClosure* closure, int argCount) {
  if (argCount != closure->function->arity) {
    runtimeError("Expected %d arguments but got %d.", closure->function->arity, argCount);
    return false;
  }

  if (vm.frameCount == FRAMES_MAX) {
    runtimeError("Stack overflow.");
    return false;
  }

  CallFrame* frame = &vm.frames[vm.frameCount++];
  frame->closure = closure;
  frame->ip = closure->function->chunk.code;
  if (vm.stackTop == NULL) {
    frame->slots = vm.stackTop;
  } else {
    frame->slots = vm.stackTop - argCount - 1;
  }
  return true;
}

static bool callValue(Value callee, int argCount) {
  if (IS_OBJ(callee)) {
    switch (OBJ_TYPE(callee)) {
    case OBJ_BOUND_METHOD: {
      ObjBoundMethod* bound = AS_BOUND_METHOD(callee);
      vm.stackTop[-argCount - 1] = bound->receiver;
      return call(bound->method, argCount);
    }
    case OBJ_CLASS: {
      ObjClass* klass = AS_CLASS(callee);
      vm.stackTop[-argCount - 1] = OBJ_VAL(newInstance(klass));
      Value initializer;
      if (tableGet(&klass->methods, OBJ_VAL(vm.initString), &initializer)) {
        return call(AS_CLOSURE(initializer), argCount);
      } else if (argCount != 0) {
        runtimeError("Expected 0 arguments but got %d.", argCount);
        return false;
      }
      return true;
    }
    case OBJ_CLOSURE:
      return call(AS_CLOSURE(callee), argCount);
    case OBJ_NATIVE: {
      NativeFn native = AS_NATIVE(callee);
      Value result;
      const char* errMsg;
      if (!native(argCount, vm.stackTop - argCount, &result, &errMsg)) {
        runtimeError("function %s: %s", AS_NATIVE_FUNCTION(callee)->name, errMsg);
        return false;
      }
      vm.stackTop -= argCount + 1;
      push(result);
      return true;
    }
    default:
      break; // Non-callable object type.
    }
  }
  runtimeError("Can only call functions and classes.");
  return false;
}


static bool invokeFromClass(ObjClass* klass, Value name, int argCount) {
  Value method;
  if (!tableGet(&klass->methods, name, &method)) {
    runtimeError("Undefined property '%s'.", AS_STRING(name)->chars);
    return false;
  }
  return call(AS_CLOSURE(method), argCount);
}

static bool invoke(Value name, int argCount) {
  Value receiver = peek(argCount);

  if (!IS_INSTANCE(receiver)) {
    runtimeError("Only instances have methods.");
    return false;
  }

  ObjInstance* instance = AS_INSTANCE(receiver);

  Value value;
  if (tableGet(&instance->fields, name, &value)) {
    vm.stackTop[-argCount - 1] = value;
    return callValue(value, argCount);
  }

  return invokeFromClass(instance->klass, name, argCount);
}


static bool bindMethod(ObjClass* klass, Value name) {
  Value method;
  if (!tableGet(&klass->methods, name, &method)) {
    return false;
  }

  ObjBoundMethod* bound = newBoundMethod(peek(0), AS_CLOSURE(method));
  pop();
  push(OBJ_VAL(bound));
  return true;
}

static ObjUpvalue* captureUpvalue(Value* local) {
  ObjUpvalue* prevUpvalue = NULL;
  ObjUpvalue* upvalue = vm.openUpvalues;
  while (upvalue != NULL && upvalue->location > local) {
    prevUpvalue = upvalue;
    upvalue = upvalue->next;
  }

  if (upvalue != NULL && upvalue->location == local) {
    return upvalue;
  }

  ObjUpvalue* createdUpvalue = newUpvalue(local);
  createdUpvalue->next = upvalue;

  if (prevUpvalue == NULL) {
    vm.openUpvalues = createdUpvalue;
  } else {
    prevUpvalue->next = createdUpvalue;
  }

  return createdUpvalue;
}

static void closeUpvalues(Value* last) {
  while (vm.openUpvalues != NULL &&
         vm.openUpvalues->location >= last) {
    ObjUpvalue* upvalue = vm.openUpvalues;
    upvalue->closed = *upvalue->location;
    upvalue->location = &upvalue->closed;
    vm.openUpvalues = upvalue->next;
  }
}

static void defineMethod(Value name) {
  Value method = peek(0);
  ObjClass* klass = AS_CLASS(peek(1));
  tableSet(&klass->methods, name, method);
  pop();
}

static InterpretResult run() {
  CallFrame* frame = &vm.frames[vm.frameCount - 1];
  uint8_t* ip = frame->ip;
#define READ_BYTE() (*ip++)
#define READ_SHORT() (ip += 2, (uint16_t)((ip[-2] << 8) | ip[-1]))
#define READ_CONSTANT() (frame->closure->function->chunk.constants.values[READ_BYTE()])
#define READ_CONSTANT_SHORT() (frame->closure->function->chunk.constants.values[READ_SHORT()])
#define READ_STRING() AS_STRING(READ_CONSTANT())
#define BINARY_OP(valueType, op) \
    do { \
      if (!IS_NUMBER(peek(0)) || !IS_NUMBER(peek(1))) { \
        runtimeError("Operands must be numbers."); \
        return INTERPRET_RUNTIME_ERROR; \
      } \
      double b = AS_NUMBER(pop()); \
      double a = AS_NUMBER(pop()); \
      push(valueType(a op b)); \
    } while (false)

for (;;) {
#ifdef DEBUG_TRACE_EXECUTION
  printf("          ");
  for (Value* slot = vm.stack; slot < vm.stackTop; slot++) {
    printf("[ ");
    printValue(*slot);
    printf(" ]");
  }
  printf("\n");
  disassembleInstruction(&frame->closure->function->chunk, (int)(ip - frame->closure->function->chunk.code));
#endif
  uint8_t instruction;
  switch (instruction = READ_BYTE()) {
  case OP_CONSTANT_SHORT: {
    Value constant = READ_CONSTANT_SHORT();
    push(constant);
    break;
  }
  case OP_CONSTANT: {
    Value constant = READ_CONSTANT();
    push(constant);
    break;
  }
  case OP_NIL: push(NIL_VAL); break;
  case OP_TRUE: push(BOOL_VAL(true)); break;
  case OP_FALSE: push(BOOL_VAL(false)); break;
  case OP_POP: pop(); break;
  case OP_SET_LOCAL: {
    uint8_t slot = READ_BYTE();
    frame->slots[slot] = peek(0);
    break;
  }
  case OP_SET_LOCAL_SHORT: {
    uint16_t slot = READ_SHORT();
    frame->slots[slot] = peek(0);
    break;
  }
  case OP_GET_LOCAL: {
    uint8_t slot = READ_BYTE();
    push(frame->slots[slot]);
    break;
  }
  case OP_GET_LOCAL_SHORT: {
    uint16_t slot = READ_SHORT();
    push(frame->slots[slot]);
    break;
  }
  case OP_GET_GLOBAL: {
    uint8_t index = READ_BYTE();
    Value value = vm.globals.values[index];
    if (IS_UNDEFINE(value)) {
      runtimeError("Undefined variable '%s'.", getGlobalNameByIndex(&vm.globalIndices, index));
      return INTERPRET_RUNTIME_ERROR;
    }
    push(value);
    break;
  }
  case OP_GET_GLOBAL_SHORT: {
    uint16_t index = READ_SHORT();
    Value value = vm.globals.values[index];
    if (IS_UNDEFINE(value)) {
      runtimeError("Undefined variable '%s'.", getGlobalNameByIndex(&vm.globalIndices, index));
      return INTERPRET_RUNTIME_ERROR;
    }
    push(value);
    break;
  }
  case OP_DEFINE_GLOBAL: {
    uint8_t index = READ_BYTE();
    vm.globals.values[index] = pop();
    break;
  }
  case OP_DEFINE_GLOBAL_SHORT: {
    uint16_t index = READ_SHORT();
    vm.globals.values[index] = pop();
    break;
  }
  case OP_SET_GLOBAL: {
    uint16_t index = READ_BYTE();
    if (IS_UNDEFINE(vm.globals.values[index])) {
      runtimeError("Undefined variable '%s'.", getGlobalNameByIndex(&vm.globalIndices, index));
      return INTERPRET_RUNTIME_ERROR;
    }
    vm.globals.values[index] = peek(0);
    break;
  }
  case OP_SET_GLOBAL_SHORT: {
    uint16_t index = READ_SHORT();
    if (IS_UNDEFINE(vm.globals.values[index])) {
      runtimeError("Undefined variable '%s'.", getGlobalNameByIndex(&vm.globalIndices, index));
      return INTERPRET_RUNTIME_ERROR;
    }
    vm.globals.values[index] = peek(0);
    break;
  }
  case OP_GET_UPVALUE: {
    uint8_t slot = READ_BYTE();
    push(*frame->closure->upvalues[slot]->location);
    break;
  }
  case OP_SET_UPVALUE: {
    uint8_t slot = READ_BYTE();
    *frame->closure->upvalues[slot]->location = peek(0);
    break;
  }
  case OP_GET_PROPERTY: {
    if (!IS_INSTANCE(peek(0))) {
      runtimeError("Only instances have properties.");
      return INTERPRET_RUNTIME_ERROR;
    }

    ObjInstance* instance = AS_INSTANCE(peek(0));
    Value constant = READ_CONSTANT();

    Value value;
    if (tableGet(&instance->fields, constant, &value)) {
      pop(); // Instance.
      push(value);
    } else if (!bindMethod(instance->klass, constant)) {
      pop(); // Instance.
      push(NIL_VAL);
    }
    break;
  }
  case OP_SET_PROPERTY: {
    if (!IS_INSTANCE(peek(1))) {
      runtimeError("Only instances have fields.");
      return INTERPRET_RUNTIME_ERROR;
    }

    ObjInstance* instance = AS_INSTANCE(peek(1));
    tableSet(&instance->fields, READ_CONSTANT(), peek(0));
    Value value = pop();
    pop();
    push(value);
    break;
  }
  case OP_GET_SUPER: {
    Value name = READ_CONSTANT();
    ObjClass* superclass = AS_CLASS(pop());

    if (!bindMethod(superclass, name)) {
      return INTERPRET_RUNTIME_ERROR;
    }
    break;
  }
  case OP_EQUAL: {
    Value b = pop();
    Value a = pop();
    push(BOOL_VAL(valuesEqual(a, b)));
    break;
  }
  case OP_GREATER:  BINARY_OP(BOOL_VAL, >); break;
  case OP_LESS:     BINARY_OP(BOOL_VAL, <); break;
  case OP_ADD: {
    if (IS_STRING(peek(0)) && IS_STRING(peek(1))) {
      concatenate();
    } else if (IS_NUMBER(peek(0)) && IS_NUMBER(peek(1))) {
      double b = AS_NUMBER(pop());
      double a = AS_NUMBER(pop());
      push(NUMBER_VAL(a + b));
    } else {
      runtimeError("Operands must be two numbers or two strings.");
      return INTERPRET_RUNTIME_ERROR;
    }
    break;
  }
  case OP_SUBTRACT: BINARY_OP(NUMBER_VAL, -); break;
  case OP_MULTIPLY: BINARY_OP(NUMBER_VAL, *); break;
  case OP_DIVIDE:   BINARY_OP(NUMBER_VAL, /); break;
  case OP_NOT: push(BOOL_VAL(isFalsey(pop()))); break;
  case OP_NEGATE: {
    if (!IS_NUMBER(peek(0))) {
      runtimeError("Operand must be a number.");
      return INTERPRET_RUNTIME_ERROR;
    }
    push(NUMBER_VAL(-AS_NUMBER(pop())));
    break;
  }
  case OP_PRINT: {
    printValue(pop());
    printf("\n");
    break;
  }
  case OP_JUMP: {
    uint16_t offset = READ_SHORT();
    ip += offset;
    break;
  }
  case OP_JUMP_IF_FALSE: {
    uint16_t offset = READ_SHORT();
    if (isFalsey(peek(0))) ip += offset;
    break;
  }
  case OP_LOOP: {
    uint16_t offset = READ_SHORT();
    ip -= offset;
    break;
  }
  case OP_DUPE: push(peek(0)); break;
  case OP_CALL: {
    int argCount = READ_BYTE();
    frame->ip = ip;
    if (!callValue(peek(argCount), argCount)) {
      return INTERPRET_RUNTIME_ERROR;
    }
    frame = &vm.frames[vm.frameCount - 1];
    ip = frame->ip;
    break;
  }
  case OP_INVOKE: {
    Value method = READ_CONSTANT();
    int argCount = READ_BYTE();
    frame->ip = ip;
    if (!invoke(method, argCount)) {
      return INTERPRET_RUNTIME_ERROR;
    }
    frame = &vm.frames[vm.frameCount - 1];
    ip = frame->ip;
    break;
  }
  case OP_SUPER_INVOKE: {
    Value method = READ_CONSTANT();
    int argCount = READ_BYTE();
    ObjClass* superclass = AS_CLASS(pop());
    frame->ip = ip;
    if (!invokeFromClass(superclass, method, argCount)) {
      return INTERPRET_RUNTIME_ERROR;
    }
    frame = &vm.frames[vm.frameCount - 1];
    ip = frame->ip;
    break;
  }
  case OP_CLOSURE: {
    ObjFunction* function = AS_FUNCTION(READ_CONSTANT());
    ObjClosure* closure = newClosure(function);
    push(OBJ_VAL(closure));
    for (int i = 0; i < closure->upvalueCount; i++) {
      uint8_t isLocal = READ_BYTE();
      uint8_t index = READ_BYTE();
      if (isLocal) {
        closure->upvalues[i] = captureUpvalue(frame->slots + index);
      } else {
        closure->upvalues[i] = frame->closure->upvalues[index];
      }
    }
    break;
  }
  case OP_CLOSE_UPVALUE:
    closeUpvalues(vm.stackTop - 1);
    pop();
    break;
  case OP_RETURN: {
    Value result = pop();
    closeUpvalues(frame->slots);
    vm.frameCount--;
    if (vm.frameCount == 0) {
      pop();
      return INTERPRET_OK;
    }

    vm.stackTop = frame->slots;
    push(result);
    frame = &vm.frames[vm.frameCount - 1];
    ip = frame->ip;
    break;
  }
  case OP_CLASS:
    push(OBJ_VAL(newClass(READ_STRING())));
    break;
  case OP_INHERIT: {
    Value superclass = peek(1);
    ObjClass* subclass = AS_CLASS(peek(0));
    if (!IS_CLASS(superclass)) {
      runtimeError("Superclass must be a class.");
      return INTERPRET_RUNTIME_ERROR;
    }

    tableAddAll(&AS_CLASS(superclass)->methods, &subclass->methods);
    pop(); // Subclass.
    break;
  }
  case OP_METHOD:
    defineMethod(READ_CONSTANT());
    break;
  }
}

#undef READ_BYTE
#undef READ_SHORT
#undef READ_CONSTANT
#undef READ_CONSTANT_SHORT
#undef READ_STRING
#undef BINARY_OP
}

InterpretResult interpret(const char* source) {
  ObjFunction* function = compile(source);
  if (function == NULL) return INTERPRET_COMPILE_ERROR;

#ifdef DEBUG_TRACE_EXECUTION
  printf("== runtime ==\n");
#endif

  push(OBJ_VAL(function));
  ObjClosure* closure = newClosure(function);
  pop();
  push(OBJ_VAL(closure));
  call(closure, 0);

  return run();
}
