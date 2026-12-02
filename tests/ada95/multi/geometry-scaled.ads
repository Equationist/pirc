-- Public child package seeing parent's private part in its body!
package Geometry.Scaled is
   function Scale (P : Point; Factor : Integer) return Point;
end Geometry.Scaled;
