// [temp.deduct.call] characterization coverage: a direct call argument's
// category is read from semantic analysis. This dependent ADL/POI case passes
// before and after the routing change, so it guards the shape rather than
// proving the transfer; FlashCpp deduces a non-reference T for both xvalues and
// prvalues.
namespace fwd {
template <class T>
int category(T&&) {
	if (__is_same(T, int)) {
		return 2;
	}
	return 9;
}
}

int&& pick(long) {
	static int storage = 0;
	return static_cast<int&&>(storage);
}

namespace N {
struct Tag {
	friend int pick(Tag) {
		return 7;
	}
};
}

template <class T>
int forwardPicked(T value) {
	return fwd::category(pick(value));
}

int main() {
	if (forwardPicked<N::Tag>(N::Tag{}) != 2) {
		return 1;
	}
	return 0;
}
