package vendor.cezanne.ai;

/** What segment() looks for. */
@VintfStability
@Backing(type="int")
enum SegmentModel {
    /** the salient object (U^2-Net) */
    OBJECTS = 0,
    /** people (U^2-Net human segmentation) */
    PEOPLE = 1,
}
