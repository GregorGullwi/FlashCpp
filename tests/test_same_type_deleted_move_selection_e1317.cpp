// A deleted move constructor is a real overload candidate: from an xvalue it
// binds exactly and beats a viable S(const S&). Spelling the parameter through
// the class alias keeps the check on the selected declaration rather than on
// the legacy class-level deleted flag, which would diagnose the same id
// without selecting the deleted declaration.
struct DeletedMoveSelected {
	using Self = DeletedMoveSelected;
	int marker;
	DeletedMoveSelected() : marker(0) {}
	DeletedMoveSelected(const DeletedMoveSelected& other) : marker(other.marker + 1) {}
	DeletedMoveSelected(Self&& other) = delete;
};

int main() {
	DeletedMoveSelected source;
	DeletedMoveSelected moved = static_cast<DeletedMoveSelected&&>(source);
	return moved.marker == 1 ? 0 : 2;
}
