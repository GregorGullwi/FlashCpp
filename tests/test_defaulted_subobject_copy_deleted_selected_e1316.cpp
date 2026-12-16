// Selecting an explicitly defaulted copy constructor whose subobject copy is
// deleted must diagnose DeletedCopyConstructor (#1316) at the copy expression,
// not accept the copy silently. Mixed native widths and a struct member keep
// the deleted-state walk on its general path.
struct WideNoCopy {
	unsigned long long wide;
	unsigned short narrow;
	WideNoCopy() : wide(0), narrow(0) {}
	WideNoCopy(const WideNoCopy&) = delete;
};

struct DefaultedCopy {
	unsigned int head;
	WideNoCopy value;
	DefaultedCopy() : head(0), value() {}
	DefaultedCopy(const DefaultedCopy&) = default;
};

int main() {
	DefaultedCopy source;
	DefaultedCopy copy(source);
	return static_cast<int>(copy.head);
}
