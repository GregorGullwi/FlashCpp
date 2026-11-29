// A chain of deferred member-base aliases must still resolve to the concrete
// conversion record under the parser template-argument recursion limit.
struct Root { template<class U> operator U() const { return U{}; } };
struct H0 { using Base = Root; };
template<class T> struct H1 { using Base = typename T::Base; };
template<class T> struct H2 { using Base = typename T::Base; };
template<class T> struct H3 { using Base = typename T::Base; };
template<class T> struct H4 { using Base = typename T::Base; };
template<class T> struct H5 { using Base = typename T::Base; };
template<class T> struct H6 { using Base = typename T::Base; };
template<class T> struct H7 { using Base = typename T::Base; };
template<class T> struct H8 { using Base = typename T::Base; };
template<class T> struct H9 { using Base = typename T::Base; };
template<class T> struct H10 { using Base = typename T::Base; };
template<class T> struct H11 { using Base = typename T::Base; };
template<class T> struct H12 { using Base = typename T::Base; };
template<class T> struct H13 { using Base = typename T::Base; };
template<class T> struct H14 { using Base = typename T::Base; };
template<class T> struct H15 { using Base = typename T::Base; };
template<class T> struct H16 { using Base = typename T::Base; };
template<class T> struct H17 { using Base = typename T::Base; };
template<class T> struct Derived : T::Base {};
int main() { Derived<H17<H16<H15<H14<H13<H12<H11<H10<H9<H8<H7<H6<H5<H4<H3<H2<H1<H0>>>>>>>>>>>>>>>>>> derived; return static_cast<int>(derived); }
