// A deleted copy constructor is a real overload candidate. From a mutable
// lvalue, the deleted S(S&) binds exactly and beats a viable S(const S&), so
// the diagnostic must follow the selected declaration rather than a
// class-level deleted flag that only sees whether some copy was deleted.
struct DeletedCopySelected {
	int marker;
	DeletedCopySelected() : marker(0) {}
	DeletedCopySelected(const DeletedCopySelected& other) : marker(other.marker + 1) {}
	DeletedCopySelected(DeletedCopySelected& other) = delete;
};

int main() {
	DeletedCopySelected source;
	DeletedCopySelected copy = source;
	return copy.marker == 1 ? 0 : 2;
}
