// Positive control: valid trailing requires clauses in the declaration shapes
// that share Parser::parse_trailing_requires_clause(). A malformed clause must
// be diagnosed without disturbing well-formed ones.
template<class T> concept C = true;
template<class T> struct S {
	int v;
	S(int x) requires C<T> : v(x) {}
	int f() const requires C<T>;
};
template<class T> int S<T>::f() const requires C<T> { return 2; }
int main() {
	S<int> s(40);
	return s.v + s.f();
}
