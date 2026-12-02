#ifndef _src_stack_stack_h
#define _src_stack_stack_h

#include "../shared/extern.h"

#ifdef _WIN32
#include <windows.h>
#define IMAGE_DATA_DIRECTORY_DEFINED
#endif

#include "cor.h"
#include "corprof.h"
#include <string>
#include <vector>

struct FunctionInfo
{
    ModuleID moduleId = 0;
    ClassID classId = 0;
    mdMethodDef token = 0;

    std::wstring className;
    std::wstring methodName;
    std::vector<std::wstring> methodTypeArgs;
};

std::wstring GetClassName(ICorProfilerInfo2* info, ClassID classId);

HRESULT GetFunctionInfo(ICorProfilerInfo2* info, FunctionID functionId, FunctionInfo& out);

std::wstring GetFunctionFullName(const FunctionInfo& fn);

#endif
