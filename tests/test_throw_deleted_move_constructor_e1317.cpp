// [except.throw]/3: throwing an xvalue copy-initializes the exception object
// through the move constructor, so a deleted move constructor is ill-formed at
// the throw expression even though a viable copy constructor exists.
struct NoMove {
	NoMove() = default;
	NoMove(const NoMove&) = default;
	NoMove(NoMove&&) = delete;
};

int main() {
	NoMove source;
	throw static_cast<NoMove&&>(source);
	return 0;
}
