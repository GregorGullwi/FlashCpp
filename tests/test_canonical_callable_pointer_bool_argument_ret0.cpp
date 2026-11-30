using FunctionPointer = int (*)(short) noexcept;

static int increment(short value) noexcept {
	return value + 1;
}

struct Record {
	short data;
	int read(long offset) const {
		return data + offset;
	}
};

using MemberFunctionPointer = int (Record::*)(long) const;
using MemberObjectPointer = short Record::*;

template<class Argument>
struct FunctionFor {
	using Pointer = unsigned long long (*)(Argument);
};

using DeepArgument = unsigned short************************************************;
using DeepFunctionPointer = FunctionFor<DeepArgument>::Pointer;

static unsigned long long wide(DeepArgument) {
	return 7;
}

static bool truth(bool value) {
	return value;
}

int select(FunctionPointer) {
	return 1;
}

int select(bool) {
	return 2;
}

int main() {
	FunctionPointer function = &increment;
	FunctionPointer null_function = nullptr;
	if (!truth(function) || truth(null_function) || !truth(*function) || select(function) != 1) {
		return 1;
	}

	MemberFunctionPointer member_function = &Record::read;
	MemberFunctionPointer null_member_function = nullptr;
	if (!truth(member_function) || truth(null_member_function)) {
		return 2;
	}

	MemberObjectPointer member_object = &Record::data;
	MemberObjectPointer null_member_object = nullptr;
	if (!truth(member_object) || truth(null_member_object)) {
		return 3;
	}

	DeepFunctionPointer deep = &wide;
	if (!truth(deep)) {
		return 4;
	}
	return 0;
}
