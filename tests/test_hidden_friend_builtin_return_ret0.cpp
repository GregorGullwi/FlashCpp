// A hidden friend of a class-template specialization must keep its built-in
// return type after the owner is materialized. The owner-type override used by
// friends returning the injected class name must not apply to built-in returns.
// The wide value would truncate if the long long friend returned int.
template <typename T>
struct Box {
	T value;

	friend int narrowResult(const Box& box) {
		return static_cast<int>(box.value) + 4;
	}

	friend long long wideResult(const Box& box) {
		return static_cast<long long>(box.value) + 5;
	}

	friend Box ownerResult(const Box&) {
		return Box{7};
	}
};

int main() {
	Box<int> small{3};
	Box<long long> wide{4000000001LL};
	long long builtin = narrowResult(small) + wideResult(wide);
	long long control = ownerResult(small).value + ownerResult(wide).value;
	return builtin == 4000000013LL && control == 14 ? 0 : 1;
}
