// A trailing requires clause must have a constraint-expression.
// The out-of-line definition scanner used to swallow a malformed clause
// ("requires ;") and keep compiling, so pin the structured diagnostic.
template<class T> concept C = true;
struct S { template<class T> requires C<T> void f(); };
template<class T> void S::f() requires ;
int main() { return 0; }
