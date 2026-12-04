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

// Exercise the encoder and its nested signature worklist at the normal stack reserve.
using DeepFunction0 = int (*)(short);
using DeepFunction1 = DeepFunction0 (*)(long long);
using DeepFunction2 = DeepFunction1 (*)(long long);
using DeepFunction3 = DeepFunction2 (*)(long long);
using DeepFunction4 = DeepFunction3 (*)(long long);
using DeepFunction5 = DeepFunction4 (*)(long long);
using DeepFunction6 = DeepFunction5 (*)(long long);
using DeepFunction7 = DeepFunction6 (*)(long long);
using DeepFunction8 = DeepFunction7 (*)(long long);
using DeepFunction9 = DeepFunction8 (*)(long long);
using DeepFunction10 = DeepFunction9 (*)(long long);
using DeepFunction11 = DeepFunction10 (*)(long long);
using DeepFunction12 = DeepFunction11 (*)(long long);
using DeepFunction13 = DeepFunction12 (*)(long long);
using DeepFunction14 = DeepFunction13 (*)(long long);
using DeepFunction15 = DeepFunction14 (*)(long long);
using DeepFunction16 = DeepFunction15 (*)(long long);
using DeepFunction17 = DeepFunction16 (*)(long long);
using DeepFunction18 = DeepFunction17 (*)(long long);
using DeepFunction19 = DeepFunction18 (*)(long long);
using DeepFunction20 = DeepFunction19 (*)(long long);
using DeepFunction21 = DeepFunction20 (*)(long long);
using DeepFunction22 = DeepFunction21 (*)(long long);
using DeepFunction23 = DeepFunction22 (*)(long long);
using DeepFunction24 = DeepFunction23 (*)(long long);
using DeepFunction25 = DeepFunction24 (*)(long long);
using DeepFunction26 = DeepFunction25 (*)(long long);
using DeepFunction27 = DeepFunction26 (*)(long long);
using DeepFunction28 = DeepFunction27 (*)(long long);
using DeepFunction29 = DeepFunction28 (*)(long long);
using DeepFunction30 = DeepFunction29 (*)(long long);
using DeepFunction31 = DeepFunction30 (*)(long long);
using DeepFunction32 = DeepFunction31 (*)(long long);
using DeepFunction33 = DeepFunction32 (*)(long long);
using DeepFunction34 = DeepFunction33 (*)(long long);
using DeepFunction35 = DeepFunction34 (*)(long long);
using DeepFunction36 = DeepFunction35 (*)(long long);
using DeepFunction37 = DeepFunction36 (*)(long long);
using DeepFunction38 = DeepFunction37 (*)(long long);
using DeepFunction39 = DeepFunction38 (*)(long long);
using DeepFunction40 = DeepFunction39 (*)(long long);
using DeepFunction41 = DeepFunction40 (*)(long long);
using DeepFunction42 = DeepFunction41 (*)(long long);
using DeepFunction43 = DeepFunction42 (*)(long long);
using DeepFunction44 = DeepFunction43 (*)(long long);
using DeepFunction45 = DeepFunction44 (*)(long long);
using DeepFunction46 = DeepFunction45 (*)(long long);
using DeepFunction47 = DeepFunction46 (*)(long long);
using DeepFunction48 = DeepFunction47 (*)(long long);
void deep_function_return(DeepFunction48) {}
