#include "Image.h"
#include "Log.h"
#include "base.h"
#include "png.h"
#include <cstdint>
#include <cerrno>
#include <csetjmp>
#include <cstdio>
#include <cstring>

#ifdef LINUX_GNU
#include <endian.h>
#if __BYTE_ORDER == __LITTLE_ENDIAN
#define __LITTLE_ENDIAN__ __LITTLE_ENDIAN
#undef __BIG_ENDIAN__
#else
#undef __LITTLE_ENDIAN__
#define __BIG_ENDIAN__ __BIG_ENDIAN
#endif
#endif

namespace DisplayOutput
{
namespace
{
/* Libpng's default reader calls fread from inside libpng.obj. If libpng was
 * linked from a .lib built with a different MSVC runtime (/MT vs /MD) than
 * this TU, passing a FILE* from fopen here into that fread triggers UCRT
 * invalid-parameter failures. Reading via a callback defined here keeps
 * fopen/fread on the same CRT. */
static void PNGCBAPI png_read_stdio(png_structp png_ptr, png_bytep data,
                                    png_size_t length)
{
    if (png_ptr == NULL)
        return;
    FILE* fp = (FILE*)png_get_io_ptr(png_ptr);
    if (fp == NULL || (length != 0 && data == NULL))
        png_error(png_ptr, "Read Error");
    size_t check = fread(data, 1, (size_t)length, fp);
    if (check != (size_t)length)
        png_error(png_ptr, "Read Error");
}

/* Without its own handler and a setjmp, libpng's error on a damaged file calls
 * abort(): the app quit at launch with only "libpng error: Read Error" on stderr.
 * This one logs the error with the file's name and jumps back to LoadPNG. */
static void PNGCBAPI png_error_log(png_structp png_ptr, png_const_charp message)
{
    const char* fileName = (const char*)png_get_error_ptr(png_ptr);
    g_Log->Error("CImage::LoadPNG: %s is damaged: %s", fileName ? fileName : "?",
                 message);
    png_longjmp(png_ptr, 1);
}
} // namespace

/*
        LoadPNG().

*/
bool CImage::LoadPNG(const std::string& _fileName)
{
    png_structp png_ptr = NULL;
    png_infop info_ptr = NULL;
    FILE* file;

    png_byte pbSig[8];
    int iBitDepth, iColorType;
    double dGamma;
    png_color_16* pBackground;
    // Assigned after the setjmp below and read after a longjmp to it, so volatile.
    png_byte** volatile ppbRowPointers = NULL;

    // open the PNG input file
    if ((file = fopen(_fileName.c_str(), "rb")) == NULL)
    {
        g_Log->Error("CImage::LoadPNG: can't open %s: %s", _fileName.c_str(),
                     strerror(errno));
        return (false);
    }

    // first check the eight byte PNG signature
    if (fread(pbSig, 1, 8, file) != 8 || png_sig_cmp(pbSig, 0, 8) != 0)
    {
        g_Log->Error("CImage::LoadPNG: %s isn't a PNG", _fileName.c_str());
        fclose(file);
        return (false);
    }

    // create the two png(-info) structures
    if ((png_ptr = png_create_read_struct(PNG_LIBPNG_VER_STRING,
                                          (png_voidp)_fileName.c_str(),
                                          png_error_log,
                                          (png_error_ptr)NULL)) == NULL)
    {
        fclose(file);
        return (false);
    }

    if ((info_ptr = png_create_info_struct(png_ptr)) == NULL)
    {
        png_destroy_read_struct(&png_ptr, NULL, NULL);
        fclose(file);
        return (false);
    }

    // A libpng error from here on lands here, logged by png_error_log.
    if (setjmp(png_jmpbuf(png_ptr)))
    {
        delete[] ppbRowPointers;
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        fclose(file);
        m_spData.reset();
        return (false);
    }

    // initialize the png structure (custom reader — see png_read_stdio comment)
    png_set_read_fn(png_ptr, file, png_read_stdio);
    png_set_sig_bytes(png_ptr, 8);

    // read all PNG info up to image data
    png_read_info(png_ptr, info_ptr);

    // get width, height, bit-depth and color-type
    png_get_IHDR(png_ptr, info_ptr, (png_uint_32*)&m_Width,
                 (png_uint_32*)&m_Height, &iBitDepth, &iColorType, NULL, NULL,
                 NULL);

    // expand images of all color-type and bit-depth to 3x8 bit RGB images
    // let the library process things like alpha, transparency, background
    if (iBitDepth == 16)
        png_set_strip_16(png_ptr);
    if (iColorType == PNG_COLOR_TYPE_PALETTE)
        png_set_expand(png_ptr);
    if (iBitDepth < 8)
        png_set_expand(png_ptr);
    if (png_get_valid(png_ptr, info_ptr, PNG_INFO_tRNS))
        png_set_expand(png_ptr);

    // set the background color to draw transparent and alpha images over.
    if (png_get_bKGD(png_ptr, info_ptr, &pBackground))
        png_set_background(png_ptr, pBackground, PNG_BACKGROUND_GAMMA_FILE, 1,
                           1.0);

    // if required set gamma conversion
    if (png_get_gAMA(png_ptr, info_ptr, &dGamma))
        png_set_gamma(png_ptr, 2.2, dGamma);

    // if( !useRGBA )
    //	png_set_bgr( png_ptr );

    // after the transformations have been registered update info_ptr data
    png_read_update_info(png_ptr, info_ptr);

    // get again width, height and the new bit-depth and color-type
    png_get_IHDR(png_ptr, info_ptr, (png_uint_32*)&m_Width,
                 (png_uint_32*)&m_Height, &iBitDepth, &iColorType, NULL, NULL,
                 NULL);
    uint32_t nChannels = png_get_channels(png_ptr, info_ptr);

    switch (nChannels)
    {
    case 1:
        m_Format = CImageFormat(eImage_I8);
        break;
    case 2:
        m_Format = CImageFormat(eImage_IA8);
        break;
    case 3:
        m_Format = CImageFormat(eImage_RGB8);
        break;
    case 4:
        m_Format = CImageFormat(eImage_RGBA8);
        break;
    }

    m_nMipMaps = 1;

    // now we can allocate memory to store the image
    m_spData =
        std::make_shared<Base::CAlignedBuffer>(getMipMappedSize(0, m_nMipMaps));

    // set the individual row-pointers to point at the correct offsets
    ppbRowPointers = new png_bytep[m_Height];
    for (uint32_t i = 0; i < m_Height; i++)
        ppbRowPointers[i] = m_spData->GetBufferPtr() + i * m_Width * nChannels;

    // now we can go ahead and just read the whole image
    png_read_image(png_ptr, ppbRowPointers);

    // read the additional chunks in the PNG file (not really needed)
    png_read_end(png_ptr, NULL);

#if defined(MAC) && !defined(__BIG_ENDIAN__)
    if (nChannels < 3)
    {
        g_Log->Warning("bad number of channels %d ...", nChannels);
    }
    else
    {
        for (uint32_t i = 0; i < m_Height; i++)
        {
            flipChannelsRB(ppbRowPointers[i], m_Width, nChannels);
        }
    }
#endif

#if (defined(MAC) || defined(LINUX_GNU)) && defined(__BIG_ENDIAN__)
    for (uint32_t i = 0; i < m_Height; i++)
    {
        flipChannels(ppbRowPointers[i], m_Width, nChannels);
    }
#endif

    SAFE_DELETE_ARRAY(ppbRowPointers);

    // and we're done
    png_destroy_read_struct(&png_ptr, &info_ptr, NULL);

    fclose(file);

    // int numChannels = m_Format.GetChannels();
    // flipChannels( m_pData, getMipMappedSize(0,m_nMipMaps) / numChannels,
    // numChannels );

    return (true);
}

} // namespace DisplayOutput
