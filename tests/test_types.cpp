#include "ksim/types.hpp"

#include <gtest/gtest.h>

using ksim::Resources;
using ksim::fits_in;

TEST(TypesTest, Arithmetic) {
  Resources a{1000, 2048}, b{250, 512};
  EXPECT_EQ(a + b, (Resources{1250, 2560}));
  EXPECT_EQ(a - b, (Resources{750, 1536}));
  a += b;
  EXPECT_EQ(a, (Resources{1250, 2560}));
  a -= b;
  EXPECT_EQ(a, (Resources{1000, 2048}));
}

TEST(TypesTest, FitsInNeedsBothDimensions) {
  EXPECT_TRUE(fits_in({1000, 1024}, {1000, 1024}));
  EXPECT_FALSE(fits_in({1001, 1}, {1000, 1024}));
  EXPECT_FALSE(fits_in({1, 1025}, {1000, 1024}));
}
