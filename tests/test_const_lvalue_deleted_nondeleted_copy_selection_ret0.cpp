// A deleted `T(T&)` is a worse match than a defaulted `T(const T&)` for a
// const lvalue. Diagnosing from a class-wide deleted flag rejects a
// construction that canonical `__is_constructible(T, const T&)` accepts.
template <typename T>
struct ConstLvalueCopy {
	T value;
	ConstLvalueCopy() : value(0) {}
	ConstLvalueCopy(ConstLvalueCopy&) = delete;
	ConstLvalueCopy(const ConstLvalueCopy&) = default;
};

struct WideConstLvalueCopy {
	unsigned long long wide;
	unsigned short narrow;
	WideConstLvalueCopy() : wide(0), narrow(0) {}
	WideConstLvalueCopy(WideConstLvalueCopy&) = delete;
	WideConstLvalueCopy(const WideConstLvalueCopy&) = default;
};

int main() {
	ConstLvalueCopy<unsigned int> source;
	const ConstLvalueCopy<unsigned int>& const_source = source;
	ConstLvalueCopy<unsigned int> direct(const_source);
	ConstLvalueCopy<unsigned int> braced{const_source};
	ConstLvalueCopy<unsigned long long> wide_source;
	const ConstLvalueCopy<unsigned long long>& const_wide_source = wide_source;
	ConstLvalueCopy<unsigned long long> wide_copy(const_wide_source);
	WideConstLvalueCopy struct_source;
	const WideConstLvalueCopy& const_struct_source = struct_source;
	WideConstLvalueCopy struct_copy(const_struct_source);
	return direct.value == 0 && braced.value == 0 && wide_copy.value == 0 &&
		struct_copy.wide == 0 && struct_copy.narrow == 0 ? 0 : 1;
}
