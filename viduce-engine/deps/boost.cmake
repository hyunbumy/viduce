# Boost, limited to the header-only Asio and UUID libraries (and the Boost
# libraries they depend on), for socket networking and session socket names.
# Exposes the Boost::asio and Boost::uuid targets.
FetchContent_Declare(boost
    URL https://github.com/boostorg/boost/releases/download/boost-1.90.0/boost-1.90.0-cmake.tar.xz
)

set(BOOST_INCLUDE_LIBRARIES asio uuid)

FetchContent_MakeAvailable(boost)
