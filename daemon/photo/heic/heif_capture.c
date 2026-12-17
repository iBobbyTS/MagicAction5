#include "heif_capture.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct nal {
    const uint8_t *data;
    size_t size;
    unsigned type;
};

struct picture {
    struct nal parameter_sets[3];
    size_t input_end;
    uint32_t item_size;
    uint32_t width;
    uint32_t height;
    uint8_t profile_tier_level[12];
    unsigned temporal_layers;
    unsigned temporal_id_nested;
    unsigned chroma_format;
    unsigned luma_depth;
    unsigned chroma_depth;
};

struct rbsp {
    const uint8_t *next;
    const uint8_t *end;
    unsigned zero_bytes;
    unsigned byte;
    unsigned bits_left;
    bool invalid;
};

struct header {
    uint8_t *data;
    size_t size;
    size_t capacity;
    bool overflow;
};

/* Find the 0x01 after at least two zeros. A possible third zero at the
 * end of the prior NAL is stripped along with trailing_zero_8bits.
 */
static size_t find_start(const uint8_t *data, size_t size, size_t pos)
{
    while (pos + 2 < size) {
        if (data[pos] == 0 && data[pos + 1] == 0 && data[pos + 2] == 1)
            return pos;
        ++pos;
    }
    return size;
}

static bool next_nal(const uint8_t *data, size_t size, size_t *start,
                     struct nal *nal)
{
    size_t begin = *start + 3;
    size_t end = find_start(data, size, begin);
    *start = end;
    while (end > begin && data[end - 1] == 0)
        --end;
    if (end - begin < 2 || (data[begin] & 0x81) || (data[begin + 1] & 0x07) == 0 ||
        (data[begin + 1] & 0xf8))
        return false;
    nal->data = data + begin;
    nal->size = end - begin;
    nal->type = data[begin] >> 1;
    return true;
}

static bool carry_nal(unsigned type)
{
    return type <= 31 || type == 39 || type == 40;
}

static uint32_t read_bits(struct rbsp *bits, unsigned count)
{
    uint32_t result = 0;
    while (count-- && !bits->invalid) {
        if (bits->bits_left == 0) {
            if (bits->next == bits->end) {
                bits->invalid = true;
                return 0;
            }
            bits->byte = *bits->next++;
            if (bits->zero_bytes == 2 && bits->byte == 3) {
                if (bits->next == bits->end || *bits->next > 3) {
                    bits->invalid = true;
                    return 0;
                }
                bits->byte = *bits->next++;
                bits->zero_bytes = 0;
            }
            bits->zero_bytes = bits->byte == 0 ? bits->zero_bytes + 1 : 0;
            bits->bits_left = 8;
        }
        result = (result << 1) | ((bits->byte >> --bits->bits_left) & 1);
    }
    return result;
}

static uint32_t read_ue(struct rbsp *bits)
{
    unsigned zeros = 0;
    while (read_bits(bits, 1) == 0 && !bits->invalid) {
        if (++zeros == 32) {
            bits->invalid = true;
            return 0;
        }
    }
    if (bits->invalid)
        return 0;
    return (UINT32_C(1) << zeros) - 1 + read_bits(bits, zeros);
}

static bool read_sps(struct picture *picture)
{
    const struct nal *sps = &picture->parameter_sets[1];
    struct rbsp bits = {.next = sps->data + 2, .end = sps->data + sps->size};
    read_bits(&bits, 4); /* sps_video_parameter_set_id */
    unsigned sub_layers = read_bits(&bits, 3);
    if (sub_layers > 6)
        return false;
    picture->temporal_layers = sub_layers + 1;
    picture->temporal_id_nested = read_bits(&bits, 1);
    for (size_t i = 0; i < sizeof(picture->profile_tier_level); ++i)
        picture->profile_tier_level[i] = (uint8_t)read_bits(&bits, 8);

    unsigned sub_profiles = 0;
    unsigned sub_levels = 0;
    for (unsigned i = 0; i < sub_layers; ++i) {
        sub_profiles |= read_bits(&bits, 1) << i;
        sub_levels |= read_bits(&bits, 1) << i;
    }
    if (sub_layers)
        read_bits(&bits, 2 * (8 - sub_layers));
    for (unsigned i = 0; i < sub_layers; ++i) {
        if (sub_profiles & (1U << i)) {
            read_bits(&bits, 32);
            read_bits(&bits, 32);
            read_bits(&bits, 24);
        }
        if (sub_levels & (1U << i))
            read_bits(&bits, 8);
    }

    read_ue(&bits); /* sps_seq_parameter_set_id */
    picture->chroma_format = read_ue(&bits);
    if (picture->chroma_format != 1)
        return false; /* This writer supports the camera's 4:2:0 encoding. */
    picture->width = read_ue(&bits);
    picture->height = read_ue(&bits);
    if (read_bits(&bits, 1)) {
        uint64_t left = read_ue(&bits);
        uint64_t right = read_ue(&bits);
        uint64_t top = read_ue(&bits);
        uint64_t bottom = read_ue(&bits);
        uint64_t horizontal = (left + right) * 2;
        uint64_t vertical = (top + bottom) * 2;
        if (horizontal >= picture->width || vertical >= picture->height)
            return false;
        picture->width -= (uint32_t)horizontal;
        picture->height -= (uint32_t)vertical;
    }
    picture->luma_depth = read_ue(&bits);
    picture->chroma_depth = read_ue(&bits);
    if (bits.invalid || picture->luma_depth > 2 || picture->chroma_depth > 2 ||
        picture->width == 0 || picture->height == 0 ||
        picture->width > 16384 || picture->height > 16384)
        return false;
    picture->luma_depth += 8;
    picture->chroma_depth += 8;
    return true;
}

static int measure_picture(const uint8_t *data, size_t size, struct picture *picture)
{
    if (size < 5 || size > ML_HEIF_MAX_ANNEXB_BYTES) {
        errno = EINVAL;
        return -1;
    }
    size_t start = find_start(data, size, 0);
    if (start == size) {
        errno = EINVAL;
        return -1;
    }
    for (size_t i = 0; i < start; ++i) {
        if (data[i] != 0) {
            errno = EINVAL;
            return -1;
        }
    }
    unsigned picture_nal_type = 0;
    struct nal nal;
    while (start < size) {
        size_t current = start;
        if (!next_nal(data, size, &start, &nal)) {
            errno = EINVAL;
            return -1;
        }
        /* These precede the next access unit when an image is already present. */
        if (picture_nal_type && (nal.type == 35 || nal.type == 39 ||
            (nal.type >= 32 && nal.type <= 34))) {
            start = current;
            break;
        }
        if (nal.type >= 32 && nal.type <= 34) {
            struct nal *set = &picture->parameter_sets[nal.type - 32];
            if (nal.size > UINT16_MAX || (set->data &&
                (set->size != nal.size || memcmp(set->data, nal.data, nal.size) != 0))) {
                errno = EINVAL;
                return -1;
            }
            *set = nal;
        }
        if (nal.type <= 31) {
            if (nal.size < 3) {
                errno = EINVAL;
                return -1;
            }
            bool is_first_slice = (nal.data[2] & 0x80) != 0;
            if (is_first_slice && picture_nal_type) {
                start = current;
                break;
            }
            if (nal.type < 16 || nal.type > 21 ||
                (!is_first_slice && nal.type != picture_nal_type)) {
                errno = EINVAL;
                return -1;
            }
            picture_nal_type = nal.type;
        }
        if (carry_nal(nal.type))
            picture->item_size += 4 + (uint32_t)nal.size;
    }
    picture->input_end = start;
    if (!picture_nal_type || !picture->parameter_sets[0].data ||
        !picture->parameter_sets[1].data || !picture->parameter_sets[2].data ||
        !read_sps(picture)) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static void put_bytes(struct header *header, const void *data, size_t size)
{
    if (header->overflow || size > header->capacity - header->size) {
        header->overflow = true;
        return;
    }
    memcpy(header->data + header->size, data, size);
    header->size += size;
}

static void pack_uint(uint8_t *data, uint32_t value, unsigned bytes)
{
    while (bytes > 0) {
        data[--bytes] = (uint8_t)value;
        value >>= 8;
    }
}

static void put_uint(struct header *header, uint32_t value, unsigned bytes)
{
    uint8_t data[4];
    pack_uint(data, value, bytes);
    put_bytes(header, data, bytes);
}

static size_t begin_box(struct header *header, const char type[4])
{
    size_t offset = header->size;
    put_uint(header, 0, 4);
    put_bytes(header, type, 4);
    return offset;
}

static size_t begin_full_box(struct header *header, const char type[4], uint8_t version)
{
    size_t offset = begin_box(header, type);
    put_uint(header, (uint32_t)version << 24, 4);
    return offset;
}

static void end_box(struct header *header, size_t offset)
{
    if (!header->overflow)
        pack_uint(header->data + offset, (uint32_t)(header->size - offset), 4);
}

static void add_decoder_config(struct header *header, const struct picture *picture)
{
    size_t hvcc = begin_box(header, "hvcC");
    put_uint(header, 1, 1); /* configurationVersion */
    put_bytes(header, picture->profile_tier_level, sizeof(picture->profile_tier_level));
    put_uint(header, 0xf000, 2); /* min_spatial_segmentation_idc is unspecified */
    put_uint(header, 0xfc, 1);   /* parallelismType is unspecified */
    put_uint(header, 0xfc | picture->chroma_format, 1);
    put_uint(header, 0xf8 | (picture->luma_depth - 8), 1);
    put_uint(header, 0xf8 | (picture->chroma_depth - 8), 1);
    put_uint(header, 0, 2); /* avgFrameRate is unspecified for a still */
    put_uint(header, (picture->temporal_layers << 3) |
                     (picture->temporal_id_nested << 2) | 3, 1);
    put_uint(header, 3, 1); /* numOfArrays */
    for (unsigned i = 0; i < 3; ++i) {
        const struct nal *nal = &picture->parameter_sets[i];
        put_uint(header, 0x80 | nal->type, 1); /* array_completeness */
        put_uint(header, 1, 2);
        put_uint(header, (uint32_t)nal->size, 2);
        put_bytes(header, nal->data, nal->size);
    }
    end_box(header, hvcc);
}

static void add_properties(struct header *header, const struct picture *picture,
                           unsigned rotation, const struct ml_heif_colour *colour)
{
    size_t iprp = begin_box(header, "iprp");
    size_t ipco = begin_box(header, "ipco");
    add_decoder_config(header, picture);

    size_t ispe = begin_full_box(header, "ispe", 0);
    put_uint(header, picture->width, 4);
    put_uint(header, picture->height, 4);
    end_box(header, ispe);
    size_t pixi = begin_full_box(header, "pixi", 0);
    put_uint(header, 3, 1);
    put_uint(header, picture->luma_depth, 1);
    put_uint(header, picture->chroma_depth, 1);
    put_uint(header, picture->chroma_depth, 1);
    end_box(header, pixi);

    if (colour) {
        size_t colr = begin_box(header, "colr");
        put_bytes(header, "nclx", 4);
        put_uint(header, colour->primaries, 2);
        put_uint(header, colour->transfer, 2);
        put_uint(header, colour->matrix, 2);
        put_uint(header, colour->full_range ? 0x80 : 0, 1);
        end_box(header, colr);
    }
    if (rotation) {
        size_t irot = begin_box(header, "irot");
        put_uint(header, rotation, 1);
        end_box(header, irot);
    }
    end_box(header, ipco);

    size_t ipma = begin_full_box(header, "ipma", 0);
    put_uint(header, 1, 4); /* entry_count */
    put_uint(header, 1, 2); /* item_ID */
    put_uint(header, 3 + (colour != NULL) + (rotation != 0), 1);
    put_uint(header, 0x81, 1); /* essential hvcC */
    put_uint(header, 0x82, 1); /* essential ispe */
    put_uint(header, 3, 1);    /* pixi */
    if (colour)
        put_uint(header, 4, 1);
    if (rotation)
        put_uint(header, 0x80 | (colour ? 5 : 4), 1);
    end_box(header, ipma);
    end_box(header, iprp);
}

static size_t begin_image_meta(struct header *header, const struct picture *picture, bool gain_map)
{
    const char *brand = picture->luma_depth > 8 || picture->chroma_depth > 8 ? "heix" : "heic";
    size_t ftyp = begin_box(header, "ftyp");
    put_bytes(header, brand, 4);
    put_uint(header, 0, 4);
    put_bytes(header, "mif1", 4);
    put_bytes(header, brand, 4);
    if (gain_map)
        put_bytes(header, "tmap", 4);
    end_box(header, ftyp);

    size_t meta = begin_full_box(header, "meta", 0);
    size_t hdlr = begin_full_box(header, "hdlr", 0);
    put_uint(header, 0, 4);
    put_bytes(header, "pict", 4);
    for (unsigned i = 0; i < 3; ++i)
        put_uint(header, 0, 4);
    put_bytes(header, "PictureHandler", sizeof("PictureHandler"));
    end_box(header, hdlr);

    size_t pitm = begin_full_box(header, "pitm", 0);
    put_uint(header, 1, 2);
    end_box(header, pitm);
    return meta;
}

static void item_entry(struct header *header, unsigned id, const char type[4], bool hidden)
{
    size_t infe = begin_full_box(header, "infe", 2);
    if (hidden && !header->overflow)
        header->data[infe + 11] = 1;
    put_uint(header, id, 2);
    put_uint(header, 0, 2);
    put_bytes(header, type, 4);
    put_bytes(header, "Image", sizeof("Image"));
    end_box(header, infe);
}

static void make_header(struct header *header, const struct picture *picture,
                        unsigned rotation, const struct ml_heif_colour *colour)
{
    size_t meta = begin_image_meta(header, picture, false);
    size_t iinf = begin_full_box(header, "iinf", 0);
    put_uint(header, 1, 2);
    item_entry(header, 1, "hvc1", false);
    end_box(header, iinf);

    size_t iloc = begin_full_box(header, "iloc", 0);
    put_uint(header, 0x44, 1); /* 4-byte offset and extent length */
    put_uint(header, 0, 1); /* no base offset */
    put_uint(header, 1, 2); /* item_count */
    put_uint(header, 1, 2); /* item_ID */
    put_uint(header, 0, 2); /* data_reference_index */
    put_uint(header, 1, 2); /* extent_count */
    size_t data_offset = header->size;
    put_uint(header, 0, 4);
    put_uint(header, picture->item_size, 4);
    end_box(header, iloc);

    add_properties(header, picture, rotation, colour);
    end_box(header, meta);
    put_uint(header, picture->item_size + 8, 4);
    put_bytes(header, "mdat", 4);
    if (!header->overflow)
        pack_uint(header->data + data_offset, (uint32_t)header->size, 4);
}

int ml_heif_dimensions(const uint8_t *annexb, size_t bytes,
                       uint32_t *width, uint32_t *height)
{
    if (!annexb || !width || !height) {
        errno = EINVAL;
        return -1;
    }
    struct picture picture = {0};
    if (measure_picture(annexb, bytes, &picture))
        return -1;
    *width = picture.width;
    *height = picture.height;
    return 0;
}

static int write_item(FILE *out,const uint8_t *annexb,size_t end)
{
    size_t start=find_start(annexb,end,0);
    struct nal nal;
    while(start<end) {
        if(!next_nal(annexb,end,&start,&nal)) {
            errno=EINVAL;
            return -1;
        }
        if(carry_nal(nal.type)) {
            uint8_t length[4];
            pack_uint(length,(uint32_t)nal.size,4);
            if(fwrite(length,1,sizeof(length),out)!=sizeof(length) ||
               fwrite(nal.data,1,nal.size,out)!=nal.size)return -1;
        }
    }
    return 0;
}

int ml_heif_write(FILE *out, const uint8_t *annexb, size_t bytes,
                  unsigned rotation_ccw_quarters, const struct ml_heif_colour *colour)
{
    if (!out || !annexb || rotation_ccw_quarters > 3) {
        errno = EINVAL;
        return -1;
    }
    struct picture picture = {0};
    if (measure_picture(annexb, bytes, &picture))
        return -1;

    struct header header = {.capacity = 512};
    for (unsigned i = 0; i < 3; ++i)
        header.capacity += picture.parameter_sets[i].size;
    header.data = malloc(header.capacity);
    if (!header.data)
        return -1;
    make_header(&header, &picture, rotation_ccw_quarters, colour);
    if (header.overflow) {
        free(header.data);
        errno = EOVERFLOW;
        return -1;
    }
    size_t written = fwrite(header.data, 1, header.size, out);
    free(header.data);
    if (written != header.size)
        return -1;
    return write_item(out,annexb,picture.input_end);
}

static void spatial_extent(struct header *h,uint32_t width,uint32_t height)
{
    size_t ispe=begin_full_box(h,"ispe",0);
    put_uint(h,width,4);
    put_uint(h,height,4);
    end_box(h,ispe);
}

static void grid_colour(struct header *h, const struct ml_heif_colour *colour)
{
    size_t colr = begin_box(h, "colr");
    put_bytes(h, "nclx", 4);
    put_uint(h, colour->primaries, 2);
    put_uint(h, colour->transfer, 2);
    put_uint(h, colour->matrix, 2);
    put_uint(h, colour->full_range ? 0x80 : 0, 1);
    end_box(h, colr);
}

static void grid_properties(struct header *h,const struct picture *picture,unsigned count,
                            uint32_t width,uint32_t height,unsigned rotation,
                            const struct ml_heif_colour *colour,
                            const struct picture *gain, unsigned gain_id,
                            const struct picture *thumb, unsigned thumb_id)
{
    size_t iprp=begin_box(h,"iprp");
    size_t ipco=begin_box(h,"ipco");
    add_decoder_config(h,picture);                         /* 1: common tile hvcC */
    spatial_extent(h,picture->width,picture->height);      /* 2: tile size */
    spatial_extent(h,width,height);                        /* 3: primary size */
    size_t pixi=begin_full_box(h,"pixi",0);                 /* 4: shared pixel depth */
    put_uint(h,3,1);
    put_uint(h,picture->luma_depth,1);
    put_uint(h,picture->chroma_depth,1);
    put_uint(h,picture->chroma_depth,1);
    end_box(h,pixi);
    if(colour)grid_colour(h,colour);
    if(rotation) {
        size_t irot=begin_box(h,"irot");
        put_uint(h,rotation,1);
        end_box(h,irot);
    }
    unsigned gain_prop = 5 + (colour != NULL) + (rotation != 0);
    if(gain) {
        const struct ml_heif_colour mono = {1, 2, 1, false};
        const struct ml_heif_colour hdr = {1, 16, 1, false};
        add_decoder_config(h,gain);
        spatial_extent(h,gain->width,gain->height);
        grid_colour(h,&mono);
        grid_colour(h,&hdr);
    }
    unsigned thumb_prop = gain_prop + (gain ? 4 : 0);
    if(thumb) {
        add_decoder_config(h,thumb);
        spatial_extent(h,thumb->width,thumb->height);
        if(gain) {
            /* The thumbnail is SDR 8-bit even for Main10 base + gain. */
            size_t depth=begin_full_box(h,"pixi",0);
            put_uint(h,3,1);
            put_uint(h,0x080808,3);
            end_box(h,depth);
        }
    }
    end_box(h,ipco);
    size_t ipma=begin_full_box(h,"ipma",0);
    put_uint(h,count+1+(gain?2:0)+(thumb!=NULL),4);
    put_uint(h,1,2);
    put_uint(h,2+(colour!=NULL)+(rotation!=0),1);
    put_uint(h,0x83,1);
    put_uint(h,4,1);
    if(colour)put_uint(h,5,1);
    if(rotation)put_uint(h,0x80|(colour?6:5),1);
    for(unsigned i=0;i<count;i++) {
        put_uint(h,i+2,2);
        put_uint(h,3,1);
        put_uint(h,0x81,1);
        put_uint(h,0x82,1);
        put_uint(h,4,1);
    }
    if(gain) {
        put_uint(h,gain_id,2);
        put_uint(h,4+(rotation!=0),1);
        put_uint(h,0x80|gain_prop,1);
        put_uint(h,0x80|(gain_prop+1),1);
        put_uint(h,4,1);
        put_uint(h,gain_prop+2,1);
        if(rotation)put_uint(h,0x80|(colour?6:5),1);
        put_uint(h,gain_id+1,2);
        put_uint(h,3,1);
        put_uint(h,0x83,1);
        put_uint(h,4,1);
        put_uint(h,gain_prop+3,1);
    }
    if(thumb) {
        put_uint(h,thumb_id,2);
        put_uint(h,3,1);
        put_uint(h,0x80|thumb_prop,1);
        put_uint(h,0x80|(thumb_prop+1),1);
        put_uint(h,gain?thumb_prop+2:4,1);
    }
    end_box(h,ipma);
    end_box(h,iprp);
}

static int write_grid_exif(FILE *out,const struct ml_heif_tile *tiles,
                            unsigned columns,unsigned rows,uint32_t width,uint32_t height,
                            unsigned rotation,const struct ml_heif_colour *colour,
                            const uint8_t *tiff,size_t tiff_bytes,const struct ml_heif_tile *gain_tile,
                           const struct ml_heif_tile *thumb_tile)
{
    if(!out || !tiles || !columns || !rows || columns>ML_HEIF_MAX_TILES ||
       rows>ML_HEIF_MAX_TILES/columns || rotation>3 ||
       !width || !height || width>16384 || height>16384 ||
       (tiff_bytes && (!tiff || tiff_bytes<8 || tiff_bytes>65527))) {
        errno=EINVAL;
        return -1;
    }
    unsigned count=columns*rows;
    struct picture pictures[ML_HEIF_MAX_TILES]={0};
    struct picture *first=&pictures[0];
    struct picture gain = {0}, thumb = {0};
    uint32_t exif=tiff_bytes?(uint32_t)tiff_bytes+4:0;
    unsigned thumb_id=count+2;
    unsigned exif_id=thumb_id+(thumb_tile!=NULL);
    unsigned gain_id=exif_id+(exif!=0);
    unsigned items=count+1+(exif!=0)+(gain_tile?2:0)+(thumb_tile!=NULL);
    uint32_t payload=8+exif;
    for(unsigned i=0;i<count;i++) {
        struct picture *tile=&pictures[i];
        if(!tiles[i].annexb){errno=EINVAL;return -1;}
        if(measure_picture(tiles[i].annexb,tiles[i].bytes,tile))return -1;
        if(tile->width!=first->width || tile->height!=first->height ||
           width>columns*tile->width || width<=(columns-1)*tile->width ||
           height>rows*tile->height || height<=(rows-1)*tile->height ||
           tile->item_size>ML_HEIF_MAX_ANNEXB_BYTES-payload) {
            errno=EINVAL;
            return -1;
        }
        for(unsigned j=0;j<3;j++) {
            const struct nal *reference=&first->parameter_sets[j],*candidate=&tile->parameter_sets[j];
            if(reference->size!=candidate->size || memcmp(reference->data,candidate->data,reference->size)) {
                errno=EINVAL;
                return -1;
            }
        }
        payload+=tile->item_size;
    }
    /* HEIF ToneMapImage version, then ISO 21496-1 one-channel metadata. */
    uint8_t map_metadata[62] = {0, 0, 0, 0, 0, 0x40};
    if(gain_tile) {
        const uint32_t fractions[] = {0,1, 2,1, 0,1, 17,8, 1,1, 0,1, 0,1};
        for(unsigned i=0;i<sizeof(fractions)/sizeof(*fractions);i++)
            pack_uint(map_metadata+6+4*i,fractions[i],4);
        if(measure_picture(gain_tile->annexb,gain_tile->bytes,&gain) ||
           first->luma_depth!=10 || first->chroma_depth!=10 ||
           gain.luma_depth!=10 || gain.chroma_depth!=10 ||
           gain.width*4!=width || gain.height*4!=height ||
           gain.item_size>ML_HEIF_MAX_ANNEXB_BYTES-payload-sizeof(map_metadata)) {
            errno=EINVAL;
            return -1;
        }
        payload+=gain.item_size+sizeof(map_metadata);
    }
    if(thumb_tile) {
        if(!thumb_tile->annexb || !thumb_tile->bytes || thumb_tile->bytes > 192 * 1024 ||
           measure_picture(thumb_tile->annexb,thumb_tile->bytes,&thumb) ||
           (!gain_tile && (first->luma_depth!=8 || first->chroma_depth!=8)) ||
           thumb.luma_depth!=8 || thumb.chroma_depth!=8 ||
           thumb.width!=320 || thumb.height<96 || thumb.height>320 || (thumb.height&1) ||
           thumb.item_size>ML_HEIF_MAX_ANNEXB_BYTES-payload) {
            errno=EINVAL;
            return -1;
        }
        payload+=thumb.item_size;
    }
    struct header h={.capacity=1024+64*count};
    for(unsigned i=0;i<3;i++)h.capacity+=first->parameter_sets[i].size+gain.parameter_sets[i].size+thumb.parameter_sets[i].size;
    if(gain_tile)h.capacity+=512;
    if(thumb_tile)h.capacity+=512;
    h.data=malloc(h.capacity);
    if(!h.data)return -1;
    size_t meta=begin_image_meta(&h,first,gain_tile!=NULL);
    size_t iinf=begin_full_box(&h,"iinf",0);
    put_uint(&h,items,2);
    item_entry(&h,1,"grid",false);
    for(unsigned i=0;i<count;i++)item_entry(&h,i+2,"hvc1",true);
    if(thumb_tile)item_entry(&h,thumb_id,"hvc1",true);
    if(exif)item_entry(&h,exif_id,"Exif",false);
    if(gain_tile) {
        item_entry(&h,gain_id,"hvc1",true);
        item_entry(&h,gain_id+1,"tmap",false);
    }
    end_box(&h,iinf);
    size_t iloc=begin_full_box(&h,"iloc",0);
    put_uint(&h,0x4400,2);
    put_uint(&h,items,2);
    size_t patches[ML_HEIF_MAX_TILES+5];
    uint32_t sizes[ML_HEIF_MAX_TILES+5];
    for(unsigned i=0;i<items;i++) {
        put_uint(&h,i+1,2);
        put_uint(&h,0,2);
        put_uint(&h,1,2);
        patches[i]=h.size;
        put_uint(&h,0,4);
        unsigned id = i+1;
        sizes[i]=i==0?8:i<=count?pictures[i-1].item_size:
            thumb_tile && id==thumb_id?thumb.item_size:
            exif && id==exif_id?exif:id==gain_id?gain.item_size:sizeof(map_metadata);
        put_uint(&h,sizes[i],4);
    }
    end_box(&h,iloc);
    size_t iref=begin_full_box(&h,"iref",0);
    size_t dimg=begin_box(&h,"dimg");
    put_uint(&h,1,2);
    put_uint(&h,count,2);
    for(unsigned i=0;i<count;i++)put_uint(&h,i+2,2);
    end_box(&h,dimg);
    if(thumb_tile) {
        size_t thmb=begin_box(&h,"thmb");
        put_uint(&h,thumb_id,2);
        put_uint(&h,1,2);
        put_uint(&h,1,2);
        end_box(&h,thmb);
    }
    if(exif) {
        size_t cdsc=begin_box(&h,"cdsc");
        put_uint(&h,exif_id,2);
        put_uint(&h,1,2);
        put_uint(&h,1,2);
        end_box(&h,cdsc);
    }
    if(gain_tile) {
        dimg=begin_box(&h,"dimg");
        put_uint(&h,gain_id+1,2);
        put_uint(&h,2,2);
        put_uint(&h,1,2);
        put_uint(&h,gain_id,2);
        end_box(&h,dimg);
    }
    end_box(&h,iref);
    grid_properties(&h,first,count,width,height,rotation,colour,gain_tile?&gain:NULL,gain_id,
                    thumb_tile?&thumb:NULL,thumb_id);
    if(gain_tile) {
        size_t groups=begin_box(&h,"grpl");
        size_t alternatives=begin_full_box(&h,"altr",0);
        put_uint(&h,items+1,4);
        put_uint(&h,2,4);
        put_uint(&h,gain_id+1,4);
        put_uint(&h,1,4);
        end_box(&h,alternatives);
        end_box(&h,groups);
    }
    end_box(&h,meta);
    put_uint(&h,payload+8,4);
    put_bytes(&h,"mdat",4);
    if(h.overflow) {
        free(h.data);
        errno=EOVERFLOW;
        return -1;
    }
    uint32_t offset=(uint32_t)h.size;
    for(unsigned i=0;i<items;i++) {
        pack_uint(h.data+patches[i],offset,4);
        offset+=sizes[i];
    }
    size_t written=fwrite(h.data,1,h.size,out);
    free(h.data);
    uint8_t descriptor[8]={0,0,(uint8_t)(rows-1),(uint8_t)(columns-1)};
    pack_uint(descriptor+4,width,2);
    pack_uint(descriptor+6,height,2);
    if(written!=h.size || fwrite(descriptor,1,sizeof(descriptor),out)!=sizeof(descriptor))return -1;
    for(unsigned i=0;i<count;i++)
        if(write_item(out,tiles[i].annexb,pictures[i].input_end))return -1;
    if(thumb_tile && write_item(out,thumb_tile->annexb,thumb.input_end))return -1;
    if(exif && (fwrite("\0\0\0\0",1,4,out)!=4 || fwrite(tiff,1,tiff_bytes,out)!=tiff_bytes))
        return -1;
    if(gain_tile && (write_item(out,gain_tile->annexb,gain.input_end) ||
                    fwrite(map_metadata,1,sizeof(map_metadata),out)!=sizeof(map_metadata)))
        return -1;
    return 0;
}

int ml_heif_write_grid_exif(FILE *out,const struct ml_heif_tile *tiles,
                            unsigned columns,unsigned rows,uint32_t width,uint32_t height,
                            unsigned rotation,const struct ml_heif_colour *colour,
                            const uint8_t *tiff,size_t tiff_bytes)
{
    return write_grid_exif(out,tiles,columns,rows,width,height,rotation,colour,tiff,tiff_bytes,NULL,NULL);
}

int ml_heif_write_grid_thumbnail(FILE *out,const struct ml_heif_tile *tiles,
                                 unsigned columns,unsigned rows,uint32_t width,uint32_t height,
                                 unsigned rotation,const uint8_t *tiff,size_t tiff_bytes,
                                 const struct ml_heif_tile *thumbnail)
{
    if(!thumbnail) { errno=EINVAL; return -1; }
    return write_grid_exif(out,tiles,columns,rows,width,height,rotation,NULL,tiff,tiff_bytes,NULL,thumbnail);
}

int ml_heif_write_hdr_grid(FILE *out,const struct ml_heif_tile *tiles,unsigned columns,unsigned rows,
                           uint32_t width,uint32_t height,unsigned rotation,const uint8_t *tiff,
                           size_t tiff_bytes,const struct ml_heif_tile *gain,const struct ml_heif_tile *thumbnail)
{
    const struct ml_heif_colour base = {1, 13, 1, false};
    if(!gain) {
        errno=EINVAL;
        return -1;
    }
    return write_grid_exif(out,tiles,columns,rows,width,height,rotation,&base,tiff,tiff_bytes,gain,thumbnail);
}

int ml_heif_write_grid(FILE *out,const struct ml_heif_tile *tiles,
                       unsigned columns,unsigned rows,uint32_t width,uint32_t height,
                       unsigned rotation,const struct ml_heif_colour *colour)
{
    return ml_heif_write_grid_exif(out,tiles,columns,rows,width,height,rotation,colour,NULL,0);
}

void ml_heif_interleave_chroma(uint8_t *uv,const uint8_t *u,const uint8_t *v,size_t samples)
{
    for(size_t i=0;i<samples;i++) {
        uv[2*i]=u[i];
        uv[2*i+1]=v[i];
    }
}
