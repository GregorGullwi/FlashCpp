// A typedef inline union may declare an explicitly defaulted copy. When a
// variant's copy is deleted, selecting that defaulted copy diagnoses
// DeletedCopyConstructor (#1316). Mixed native widths keep the walk general.
struct WideNoCopy {
	unsigned long long wide;
	unsigned short narrow;
	WideNoCopy() : wide(0), narrow(0) {}
	WideNoCopy(const WideNoCopy&) = delete;
};

typedef union DeletedVariantTypedefUnion {
	unsigned long long padding;
	unsigned short tag;
	WideNoCopy value;
	DeletedVariantTypedefUnion() : padding(0) {}
	DeletedVariantTypedefUnion(const DeletedVariantTypedefUnion&) = default;
} DeletedVariantTypedefUnion;

int main() {
	DeletedVariantTypedefUnion source;
	DeletedVariantTypedefUnion copy(source);
	return static_cast<int>(copy.padding);
}
