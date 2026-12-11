// Deep same-type selection chain: the deleted move/defaulted copy shape from
// the brace-init regression must keep resolving at increasing logical template
// depth without growing native stack frames or requiring a larger stack limit.
template <unsigned N>
struct DeepCopy {
	unsigned long long value;
	DeepCopy() : value(N) {}
	DeepCopy(const DeepCopy&) = default;
	DeepCopy(DeepCopy&&) = delete;
};

template <unsigned N>
unsigned long long build() {
	DeepCopy<N> source;
	DeepCopy<N> copy{source};
	if constexpr (N > 0) {
		return copy.value + build<N - 1>();
	} else {
		return copy.value;
	}
}

int main() {
	return build<20>() == 210 ? 0 : 1;
}
