// make_ts <out.ts> <seconds> <Mbit/s>: a transport stream as a broadcaster writes it, from the generator
// of the reader's own trial: H.264 in groups of 49, a PES for each picture, AAC sent half a second late,
// clocks, tables and padding in between. Prints how many pictures and sound packets went in.
#include "../../trials/ts-reader/film.hpp"
#include <cstdio>
#include <cstdlib>
int main(int argc, char** argv) {
  if (argc < 4) return 2;
  tsr::Recipe recipe;
  recipe.seconds = std::atof(argv[2]);
  recipe.megabits = std::atof(argv[3]);
  const tsr::Film film(recipe);
  FILE* out = std::fopen(argv[1], "wb");
  if (!out || std::fwrite(film.file.data(), 1, film.file.size(), out) != film.file.size() || std::fclose(out)) return 1;
  std::printf("{\"pictures\":%zu,\"sound packets\":%zu,\"bytes\":%zu}\n", film.video.size(), film.audio.size(), film.file.size());
}
