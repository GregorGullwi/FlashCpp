// The second translation unit's anonymous `Anon` is a different type from the
// first unit's: this one is 24 bytes, the first is 4.
namespace {
struct Anon {
	long long first;
	long long second;
	long long third;
};
}

template<class T>
int anonymousWidth() {
	return static_cast<int>(sizeof(T));
}

int secondTranslationUnitWidth() {
	return anonymousWidth<Anon>();
}
