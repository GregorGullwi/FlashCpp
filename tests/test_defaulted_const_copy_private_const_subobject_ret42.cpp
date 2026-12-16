// A public mutable-only copy does not make a const defaulted copy viable when
// the subobject's const copy exists but is private. Mixed native widths and a
// base variant check that access is still judged per edge (base vs member).
class MutablePublicConstPrivate {
	unsigned long long wide;
public:
	MutablePublicConstPrivate() : wide(0) {}
	MutablePublicConstPrivate(MutablePublicConstPrivate& other) : wide(other.wide) {}
private:
	MutablePublicConstPrivate(const MutablePublicConstPrivate&);
};

struct ConstDefaultedHolder {
	unsigned short tag;
	MutablePublicConstPrivate value;
	ConstDefaultedHolder() : tag(0), value() {}
	ConstDefaultedHolder(const ConstDefaultedHolder&) = default;
};

struct ConstDefaultedDerived : MutablePublicConstPrivate {
	unsigned int tag;
	ConstDefaultedDerived() : tag(0) {}
	ConstDefaultedDerived(const ConstDefaultedDerived&) = default;
};

int main() {
	const bool member_deleted = !__is_constructible(ConstDefaultedHolder, const ConstDefaultedHolder&);
	const bool base_deleted = !__is_constructible(ConstDefaultedDerived, const ConstDefaultedDerived&);
	return member_deleted && base_deleted ? 42 : 0;
}
