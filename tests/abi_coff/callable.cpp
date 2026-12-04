namespace abi {
struct Owner {
	char small;
	long long wide;
	int method(short);
	int qualified(unsigned int, double) const & noexcept;
};

using PlainFunction = int(int);
using NoexceptFunction = long(long long, double) noexcept;
using FunctionReference = int (&)(unsigned short);
using DoublePointer = int (**)(int);
using NestedCall = int (*(*)(short))(long);
using MemberObject = int Owner::*;
using MemberFunction = int (Owner::*)(short);
using QualifiedMemberFunction = int (Owner::*)(unsigned int, double) const & noexcept;
using StructuredReturn = long long* (Owner::*)(unsigned short);
using DeepCall = int(********************************)(long long);
}

void plain_function(abi::PlainFunction) {}
void noexcept_function(abi::NoexceptFunction) {}
void function_reference(abi::FunctionReference) {}
void double_pointer(abi::DoublePointer) {}
void nested_call(abi::NestedCall) {}
void member_object(abi::MemberObject) {}
void member_function(abi::MemberFunction) {}
void qualified_member_function(abi::QualifiedMemberFunction) {}
void structured_return(abi::StructuredReturn) {}
void repeated_function(int (*)(abi::Owner), int (*)(abi::Owner)) {}
void repeated_member(int (abi::Owner::*)(short), int (abi::Owner::*)(short)) {}
void repeated_object(int abi::Owner::*, abi::Owner) {}
void deep_call(abi::DeepCall) {}
void nested_backrefs(int (*)(abi::Owner, abi::Owner), abi::Owner) {}
void variadic_call(int (*)(int, ...)) {}
void cv_member_object(const long long abi::Owner::*) {}
void reference_member_pointer(int (abi::Owner::*&)(short)) {}
void qualified_free_pointer(int (* const)(short)) {}
