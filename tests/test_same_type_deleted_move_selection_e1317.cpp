// An xvalue selects the deleted move constructor over the viable copy
// constructor; the deleted declaration, not the class-level flag, drives the
// diagnosis.
struct DeletedMoveSelected {
	DeletedMoveSelected() = default;
	DeletedMoveSelected(const DeletedMoveSelected&) = default;
	DeletedMoveSelected(DeletedMoveSelected&&) = delete;
};

int main() {
	DeletedMoveSelected source;
	DeletedMoveSelected moved = static_cast<DeletedMoveSelected&&>(source);
	return 0;
}
