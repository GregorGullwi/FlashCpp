// An inaccessible subobject copy deletes the enclosing explicitly defaulted
// copy constructor. A protected base copy is reachable from the derived
// defaulted copy and stays usable, so it is the control. Mixed native widths
// keep lookup on the real signature rather than layout shortcuts.
class PrivateCopyMember {
	unsigned long long wide;
public:
	PrivateCopyMember() : wide(0) {}
private:
	PrivateCopyMember(const PrivateCopyMember&);
};

class PrivateCopyBase {
	unsigned short narrow;
public:
	PrivateCopyBase() : narrow(0) {}
private:
	PrivateCopyBase(const PrivateCopyBase&);
};

class ProtectedCopyBase {
	unsigned char tag;
public:
	ProtectedCopyBase() : tag(0) {}
protected:
	ProtectedCopyBase(const ProtectedCopyBase&) {}
};

struct DefaultedPrivateMember {
	unsigned int head;
	PrivateCopyMember value;
	DefaultedPrivateMember() : head(0), value() {}
	DefaultedPrivateMember(const DefaultedPrivateMember&) = default;
};

struct DefaultedPrivateBase : PrivateCopyBase {
	unsigned long long head;
	DefaultedPrivateBase() : head(0) {}
	DefaultedPrivateBase(const DefaultedPrivateBase&) = default;
};

struct DefaultedProtectedBase : ProtectedCopyBase {
	unsigned int head;
	DefaultedProtectedBase() : head(0) {}
	DefaultedProtectedBase(const DefaultedProtectedBase&) = default;
};

int main() {
	const bool member_deleted = !__is_constructible(DefaultedPrivateMember, const DefaultedPrivateMember&);
	const bool base_deleted = !__is_constructible(DefaultedPrivateBase, const DefaultedPrivateBase&);
	const bool protected_usable = __is_constructible(DefaultedProtectedBase, const DefaultedProtectedBase&);
	return member_deleted && base_deleted && protected_usable ? 42 : 0;
}
