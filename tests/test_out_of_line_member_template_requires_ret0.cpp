// Out-of-line member function templates carry a requires-clause on their
// template head. The scanner must parse that clause instead of treating its
// braces as the function body, and an equivalent clause must merge with the
// in-class declaration's identity while a concept constraint on the template
// parameter keeps working.
template <class T> concept OutOfLineAlways = sizeof(T) > 0;
template <class T> concept OutOfLineProbe = requires(T value) { value.probe(); };

struct OutOfLineProbeTarget {
	int probe() const {
		return 42;
	}
};

template <class OwnerTag>
struct OutOfLineRequiresBox {
	template <class T> requires OutOfLineAlways<T> int identity(T value);
	template <OutOfLineAlways T> int classify(T value);
	template <class T> requires OutOfLineProbe<T> int callProbe(T value);
};

template <class OwnerTag>
template <class T> requires OutOfLineAlways<T>
int OutOfLineRequiresBox<OwnerTag>::identity(T value) {
	return value;
}

template <class OwnerTag>
template <OutOfLineAlways T>
int OutOfLineRequiresBox<OwnerTag>::classify(T value) {
	return static_cast<int>(sizeof(T));
}

template <class OwnerTag>
template <class T> requires requires(T value) { value.probe(); }
int OutOfLineRequiresBox<OwnerTag>::callProbe(T value) {
	return value.probe();
}

int main() {
	OutOfLineRequiresBox<int> box;
	if (box.identity(42) != 42) {
		return 1;
	}
	if (box.classify(3) != 4) {
		return 2;
	}
	if (box.callProbe(OutOfLineProbeTarget{}) != 42) {
		return 3;
	}
	return 0;
}
