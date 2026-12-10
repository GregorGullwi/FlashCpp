// The deleted copy constructor is a real candidate: it wins for an lvalue
// even when an unrelated converting constructor is present, and the diagnostic
// follows the selected declaration rather than a class-wide deleted flag.
struct DeletedCopySelected {
	DeletedCopySelected() = default;
	DeletedCopySelected(int) {}
	DeletedCopySelected(const DeletedCopySelected&) = delete;
};

int main() {
	DeletedCopySelected source(1);
	DeletedCopySelected copy = source;
	return 0;
}
