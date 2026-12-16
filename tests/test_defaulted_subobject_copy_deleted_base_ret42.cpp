// A deleted or inaccessible copy in a base class deletes the derived class's
// explicitly defaulted copy constructor. Mixed native widths cover both paths.
struct NoCopyBase {
	unsigned long long wide;
	NoCopyBase() : wide(0) {}
	NoCopyBase(const NoCopyBase&) = delete;
};

class PrivateNoCopyBase {
	unsigned short narrow;
public:
	PrivateNoCopyBase() : narrow(0) {}
private:
	PrivateNoCopyBase(const PrivateNoCopyBase&);
};

struct DefaultedDerived : NoCopyBase {
	unsigned int tag;
	DefaultedDerived() : tag(0) {}
	DefaultedDerived(const DefaultedDerived&) = default;
};

struct DefaultedPrivateDerived : PrivateNoCopyBase {
	unsigned long long tag;
	DefaultedPrivateDerived() : tag(0) {}
	DefaultedPrivateDerived(const DefaultedPrivateDerived&) = default;
};

int main() {
	const bool base_deleted = !__is_constructible(DefaultedDerived, const DefaultedDerived&);
	const bool private_deleted = !__is_constructible(DefaultedPrivateDerived, const DefaultedPrivateDerived&);
	return base_deleted && private_deleted ? 42 : 0;
}
